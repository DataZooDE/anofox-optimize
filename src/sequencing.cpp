#include "sequencing.hpp"

#include "duckdb/common/exception.hpp"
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
#include <limits>
#include <numeric>
#include <vector>

namespace duckdb {

namespace {

struct Sequence {
	vector<idx_t> order;
	double total_setup = 0;
	bool proven = false;  // sequence_exact's answer: the proven optimum
	bool refused = false; // outside sequence_exact's limit: no answer
};

//! The largest instance sequence_exact solves. Held-Karp keeps one cost and one
//! predecessor per (set of jobs run, last job): 2^15 * 15 = 491,520 states,
//! about 4.4 MB (an 8-byte cost and a 1-byte predecessor each), and 2^15 * 15 * 15
//! = 7.4 million transitions, a few milliseconds natively and well under a second
//! in DuckDB-Wasm. Each further job doubles both and adds a little: 20 jobs would
//! need 168 MB, too much for a browser tab.
constexpr idx_t SEQUENCE_EXACT_MAX_JOBS = 15;

double TotalSetup(const vector<double> &m, idx_t n, const vector<idx_t> &order) {
	double total = 0;
	for (idx_t k = 1; k < order.size(); k++) {
		total += m[order[k - 1] * n + order[k]];
	}
	return total;
}

//! Jobs in the order given. The do-nothing baseline: a search needs a
//! valid option that is usually poor, or every member looks equally good.
Sequence AsGiven(const vector<double> &m, idx_t n) {
	Sequence s;
	s.order.resize(n);
	std::iota(s.order.begin(), s.order.end(), 0);
	s.total_setup = TotalSetup(m, n, s.order);
	return s;
}

//! Repeatedly jump to the cheapest unvisited successor. Fast, and the
//! classic failure mode is stranding an expensive job until last.
Sequence NearestNeighbour(const vector<double> &m, idx_t n) {
	Sequence s;
	vector<bool> visited(n, false);
	idx_t current = 0;
	visited[0] = true;
	s.order.push_back(0);
	for (idx_t step = 1; step < n; step++) {
		idx_t best = n;
		double best_cost = 0;
		for (idx_t j = 0; j < n; j++) {
			if (visited[j]) {
				continue;
			}
			const double cost = m[current * n + j];
			if (best == n || cost < best_cost) {
				best = j;
				best_cost = cost;
			}
		}
		visited[best] = true;
		s.order.push_back(best);
		current = best;
	}
	s.total_setup = TotalSetup(m, n, s.order);
	return s;
}

//! Nearest-neighbour, then 2-opt: reverse any segment whose reversal
//! lowers total setup, until none does. This is the member that can
//! actually escape a bad greedy start.
Sequence TwoOpt(const vector<double> &m, idx_t n) {
	Sequence s = NearestNeighbour(m, n);
	bool improved = true;
	while (improved) {
		improved = false;
		for (idx_t i = 0; i + 1 < s.order.size() && !improved; i++) {
			for (idx_t k = i + 1; k < s.order.size(); k++) {
				auto candidate = s.order;
				std::reverse(candidate.begin() + static_cast<int64_t>(i),
				             candidate.begin() + static_cast<int64_t>(k) + 1);
				const double cost = TotalSetup(m, n, candidate);
				if (cost < s.total_setup - 1e-12) {
					s.order = std::move(candidate);
					s.total_setup = cost;
					improved = true;
					break;
				}
			}
		}
	}
	return s;
}

//! The PROVEN optimum by Held-Karp dynamic programming over (set of jobs run,
//! last job): the cheapest open path through the set that ends at that job.
//! The objective is the same as every member's: setups summed along the order,
//! any job first, no return to the start. Unlike 2-opt it never assumes that a
//! setup costs the same both ways, so one-way setups are handled exactly.
//! Each state's cost is a prefix sum in path order, the same left-to-right sum
//! TotalSetup takes, and adding a setup never reorders two prefix costs, so the
//! minimum survives rounding. Refuses above SEQUENCE_EXACT_MAX_JOBS.
Sequence ExactSequence(const vector<double> &m, idx_t n) {
	Sequence s;
	if (n > SEQUENCE_EXACT_MAX_JOBS) {
		s.refused = true;
		return s;
	}
	if (n == 1) {
		s.order = {0};
		s.proven = true;
		return s;
	}
	const idx_t full = idx_t(1) << n;
	const double inf = std::numeric_limits<double>::infinity();
	vector<double> cost(full * n, inf);
	vector<uint8_t> prev(full * n, 0);
	for (idx_t j = 0; j < n; j++) {
		cost[(idx_t(1) << j) * n + j] = 0;
	}
	for (idx_t mask = 1; mask < full; mask++) {
		for (idx_t last = 0; last < n; last++) {
			const double base = cost[mask * n + last];
			if (!(mask >> last & 1) || base == inf) {
				continue;
			}
			for (idx_t nxt = 0; nxt < n; nxt++) {
				if (mask >> nxt & 1) {
					continue;
				}
				const idx_t to = (mask | (idx_t(1) << nxt)) * n + nxt;
				const double c = base + m[last * n + nxt];
				if (c < cost[to]) {
					cost[to] = c;
					prev[to] = static_cast<uint8_t>(last);
				}
			}
		}
	}
	idx_t last = 0;
	for (idx_t j = 1; j < n; j++) {
		if (cost[(full - 1) * n + j] < cost[(full - 1) * n + last]) {
			last = j;
		}
	}
	idx_t mask = full - 1;
	while (true) {
		s.order.push_back(last);
		if (mask == (idx_t(1) << last)) {
			break;
		}
		const idx_t p = prev[mask * n + last];
		mask ^= idx_t(1) << last;
		last = p;
	}
	std::reverse(s.order.begin(), s.order.end());
	s.total_setup = TotalSetup(m, n, s.order);
	s.proven = true;
	return s;
}

//! Inside sequence_exact's limit the proven optimum (no heuristic can beat it);
//! above it the best of the heuristics.
Sequence BestOfSequence(const vector<double> &m, idx_t n) {
	if (n <= SEQUENCE_EXACT_MAX_JOBS) {
		return ExactSequence(m, n);
	}
	auto best = TwoOpt(m, n);
	for (auto candidate : {NearestNeighbour(m, n), AsGiven(m, n)}) {
		if (candidate.total_setup < best.total_setup) {
			best = candidate;
		}
	}
	return best;
}

//! A lower bound on total setup. An open path over n jobs has n - 1
//! transitions: every job but the first is entered once, every job but the
//! last is left once. So the total is at least the sum of each job's cheapest
//! INCOMING setup without the largest of those (the first job's, at best),
//! and likewise for the cheapest OUTGOING setups; the bound is the larger.
double SetupLowerBound(const vector<double> &m, idx_t n) {
	if (n < 2) {
		return 0;
	}
	auto bound = [&](bool incoming) {
		double total = 0, largest = -std::numeric_limits<double>::infinity();
		for (idx_t j = 0; j < n; j++) {
			double cheapest = std::numeric_limits<double>::infinity();
			for (idx_t i = 0; i < n; i++) {
				if (i != j) {
					cheapest = std::min(cheapest, incoming ? m[i * n + j] : m[j * n + i]);
				}
			}
			total += cheapest;
			largest = std::max(largest, cheapest);
		}
		return total - largest;
	};
	return std::max(bound(true), bound(false));
}

} // namespace

static void AddSequencingFunction(ExtensionLoader &loader, const string &name,
                                  Sequence (*fn)(const vector<double> &, idx_t),
                                  const string &description, const string &example, const string &alias_of) {
	auto return_type = StructWithCertificate(
	    {{"order", LogicalType::LIST(LogicalType::BIGINT)}, {"total_setup", LogicalType::DOUBLE}});

	ScalarFunction function(
	    duckdb_compat::FunctionName(name), {LogicalType::LIST(LogicalType::DOUBLE), LogicalType::BIGINT}, return_type,
	    [fn, name](DataChunk &args, ExpressionState &, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		    PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		    const idx_t count = args.size();
		    result.SetVectorType(VectorType::FLAT_VECTOR);

		    UnifiedVectorFormat m_data, n_data;
		    duckdb_compat::ToUnifiedFormat(args.data[0], count, m_data);
		    duckdb_compat::ToUnifiedFormat(args.data[1], count, n_data);
		    auto m_lists = UnifiedVectorFormat::GetData<list_entry_t>(m_data);
		    auto n_vals = UnifiedVectorFormat::GetData<int64_t>(n_data);

		    auto &m_child = ListVector::GetEntry(args.data[0]);
		    UnifiedVectorFormat mc;
		    duckdb_compat::ToUnifiedFormat(m_child, ListVector::GetListSize(args.data[0]), mc);
		    auto m_vals = UnifiedVectorFormat::GetData<double>(mc);

		    auto &entries = StructVector::GetEntries(result);
		    auto &order_vec = duckdb_compat::StructChild(entries[0]);
		    auto order_out = duckdb_compat::FlatData<list_entry_t>(order_vec);
		    auto setup_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[1]));
		    idx_t order_offset = 0;

		    for (idx_t row = 0; row < count; row++) {
			    const auto mi = m_data.sel->get_index(row);
			    const auto ni = n_data.sel->get_index(row);
			    if (!m_data.validity.RowIsValid(mi) || !n_data.validity.RowIsValid(ni)) {
				    FlatVector::SetNull(result, row, true);
				    order_out[row].offset = order_offset;
				    order_out[row].length = 0;
				    setup_out[row] = 0;
				    continue;
			    }
			    const int64_t n_signed = n_vals[ni];
			    if (n_signed < 0) {
				    throw InvalidInputException("job count must be >= 0, got %lld",
				                                static_cast<long long>(n_signed));
			    }
			    const idx_t n = static_cast<idx_t>(n_signed);
			    const auto entry = m_lists[mi];
			    if (entry.length != n * n) {
				    throw InvalidInputException(
				        "setup matrix has %llu entries but %llu jobs need exactly %llu "
				        "(an n*n matrix flattened row-major, setup[i*n+j] = cost of "
				        "running j immediately after i)",
				        static_cast<uint64_t>(entry.length), static_cast<uint64_t>(n),
				        static_cast<uint64_t>(n * n));
			    }

			    vector<double> m;
			    m.reserve(entry.length);
			    for (idx_t i = 0; i < entry.length; i++) {
				    const auto idx = mc.sel->get_index(entry.offset + i);
				    if (!mc.validity.RowIsValid(idx)) {
					    throw InvalidInputException(
					        "setup matrix entry %llu (row %llu, column %llu) is NULL — a "
					        "NULL cost cannot be compared, so that transition would be "
					        "silently unreachable",
					        static_cast<uint64_t>(i), static_cast<uint64_t>(i / (n ? n : 1)),
					        static_cast<uint64_t>(n ? i % n : 0));
				    }
				    const double v = m_vals[idx];
				    if (!std::isfinite(v)) {
					    throw InvalidInputException(
					        "setup matrix entry %llu is %f — costs must be finite; a "
					        "non-finite cost silently defeats every comparison",
					        static_cast<uint64_t>(i), v);
				    }
				    m.push_back(v);
			    }

			    const auto seq = n == 0 ? Sequence {} : fn(m, n);
			    if (seq.refused) {
				    // Outside the member's limit: guarantee 'refused', every other field NULL.
				    FlatVector::SetNull(order_vec, row, true);
				    order_out[row].offset = order_offset;
				    order_out[row].length = 0;
				    FlatVector::SetNull(duckdb_compat::StructChild(entries[1]), row, true);
				    PutCertificate(entries, row, Certificate::Refused());
				    continue;
			    }
			    FlatVector::SetNull(order_vec, row, false);
			    FlatVector::SetNull(duckdb_compat::StructChild(entries[1]), row, false);
			    setup_out[row] = seq.total_setup;
			    order_out[row].offset = order_offset;
			    order_out[row].length = seq.order.size();
			    ListVector::Reserve(order_vec, order_offset + seq.order.size());
			    auto order_child = duckdb_compat::FlatData<int64_t>(ListVector::GetEntry(order_vec));
			    for (idx_t i = 0; i < seq.order.size(); i++) {
				    // 1-based, the SQL convention: items[order[i]] is the i-th item to run.
				    order_child[order_offset + i] = static_cast<int64_t>(seq.order[i] + 1);
			    }
			    order_offset += seq.order.size();
			    PutCertificate(entries, row,
			                   seq.proven ? Certificate::Exact(seq.total_setup)
			                              : CertifyMinimum(seq.total_setup, SetupLowerBound(m, n)));
		    }
		    duckdb_compat::MutableValidity(ListVector::GetEntry(order_vec)).SetAllValid(order_offset);
		    ListVector::SetListSize(order_vec, order_offset);
		    FinishResult(args, result);
	    });

	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of,
	                      {"setup_matrix", "n_jobs"}, {"optimize", "sequencing"});
}

static void AddSequencingFamily(ExtensionLoader &loader, const string &short_name,
                                Sequence (*fn)(const vector<double> &, idx_t),
                                const string &description, const string &example) {
	const string canonical = "anofox_optimize_" + short_name;
	AddSequencingFunction(loader, canonical, fn, description, "anofox_optimize_" + example, "");
	AddSequencingFunction(loader, "opt_" + short_name, fn, description, "opt_" + example, canonical);
}

void RegisterSequencingFunctions(ExtensionLoader &loader) {
	const string matrix_note =
	    " `setup` is the n*n matrix flattened ROW-MAJOR: setup[i*n+j] is the cost of "
	    "running job j immediately after job i; it need not be symmetric (one-way setups, e.g. light-to-dark "
	    "colour changes, are the usual case), and the diagonal is ignored. The objective is the total setup of an "
	    "OPEN path: any job may run first, the first job has no setup, and there is no return to the start. "
	    "Returns a 1-based job order (items[order[i]] is the i-th job to run) and the "
	    "total setup cost of that order. The result ends with guarantee, bound and gap on total_setup. For the "
	    "heuristic members bound is a LOWER bound (every job but the first is entered once and every job but the "
	    "last is left once, so the cheapest incoming setups, less the largest of them, or likewise the outgoing "
	    "ones, whichever is larger), gap = (total_setup - bound) / max(total_setup, 1), and guarantee is "
	    "'heuristic', or 'exact' when the order meets the bound; that bound ignores that the transitions must form "
	    "one path, so it is often far below the optimum and a large gap need not mean a poor order. sequence_exact "
	    "(and best_of, which runs it) returns guarantee 'exact', bound = total_setup and gap 0 for at most " +
	    std::to_string(SEQUENCE_EXACT_MAX_JOBS) +
	    " jobs; above that sequence_exact returns guarantee 'refused' with every other field NULL.";
	const string one_way =
	    " WEAK ON ONE-WAY SETUPS: on asymmetric matrices even the best of the three heuristics was measured at "
	    "1.34x to 2.2x the optimum in 13 of 36 variants; use sequence_exact (or best_of) up to " +
	    std::to_string(SEQUENCE_EXACT_MAX_JOBS) + " jobs.";
	AddSequencingFamily(
	    loader, "sequence_as_given", AsGiven,
	    "Sequences jobs in the order given, changing nothing. The do-nothing baseline "
	    "and usually poor; included so a search has a valid option to move away from "
	    "rather than seeing every member look equally good." + matrix_note,
	    "sequence_as_given([0.0,5.0,9.0,5.0,0.0,3.0,9.0,3.0,0.0], 3)");
	AddSequencingFamily(
	    loader, "sequence_nearest_neighbour", NearestNeighbour,
	    "Sequences jobs by repeatedly jumping to the cheapest unvisited successor, "
	    "starting from job 0 (the first row), which it never reconsiders. Fast and usually far better than the "
	    "given order; its classic failure is stranding an expensive job until last, which it cannot "
	    "then undo, and with one-way setups a cheap step now can force a dear one back later." + one_way +
	        matrix_note,
	    "sequence_nearest_neighbour([0.0,5.0,9.0,5.0,0.0,3.0,9.0,3.0,0.0], 3)");
	AddSequencingFamily(
	    loader, "sequence_two_opt", TwoOpt,
	    "Sequences jobs by nearest-neighbour and then improves with 2-OPT: reverses "
	    "any segment whose reversal lowers total setup, until none does, at O(n^2) per improving pass. A local "
	    "optimum, not a proven one. 2-opt is built for symmetric costs: reversing a segment makes every setup "
	    "inside it run BACKWARDS, so with one-way setups most of its moves pay the expensive direction and it "
	    "often stops where nearest-neighbour left it." + one_way + matrix_note,
	    "sequence_two_opt([0.0,5.0,9.0,5.0,0.0,3.0,9.0,3.0,0.0], 3)");
	AddSequencingFamily(
	    loader, "sequence_exact", ExactSequence,
	    "The PROVEN OPTIMUM by Held-Karp dynamic programming over (set of jobs run, last job), for symmetric "
	    "and one-way (asymmetric) setups alike. Sequencing with setups is an asymmetric travelling-salesman "
	    "path, NP-hard, so this is exponential: LIMIT " +
	        std::to_string(SEQUENCE_EXACT_MAX_JOBS) +
	        " jobs (2^n * n states, about 4.4 MB and a few milliseconds at the limit); above it the result is "
	        "guarantee 'refused' with order, total_setup, bound and gap NULL (use best_of or two_opt)." +
	        matrix_note,
	    "sequence_exact([0.0,5.0,9.0,5.0,0.0,3.0,9.0,3.0,0.0], 3)");
	AddSequencingFamily(
	    loader, "sequence_best_of", BestOfSequence,
	    "For at most " + std::to_string(SEQUENCE_EXACT_MAX_JOBS) +
	        " jobs runs sequence_exact and returns the proven optimum (guarantee 'exact'). Above that runs the "
	        "heuristics (two_opt, nearest_neighbour, as_given) and returns whichever had the lowest total setup: "
	        "it never loses to any of them, but it is only as good as they are, and on one-way setups they were "
	        "measured at 1.34x to 2.2x the optimum in 13 of 36 asymmetric variants." +
	        matrix_note,
	    "sequence_best_of([0.0,5.0,9.0,5.0,0.0,3.0,9.0,3.0,0.0], 3)");
}

} // namespace duckdb
