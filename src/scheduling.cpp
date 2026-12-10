#include "scheduling.hpp"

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
#include <string>
#include <vector>

namespace duckdb {

namespace {

struct Schedule {
	vector<idx_t> order;
	double total_weighted_tardiness = 0;
	double makespan = 0;
	bool proven = false;  // schedule_exact's answer: the proven optimum
	bool refused = false; // outside the member's documented limit: guarantee 'refused', every field NULL
};

struct Instance {
	vector<double> processing, due, priority, setup;
	idx_t n = 0;
	//! setup[from*(n+1)+to] with index 0 meaning "the virtual start", so
	//! the first job's setup is charged like every other transition.
	double SetupCost(idx_t from, idx_t to) const {
		return setup[from * (n + 1) + to];
	}
};

//! Score an order: walk it, charging setup then processing, and
//! accumulate priority-weighted lateness.
Schedule Evaluate(const Instance &inst, vector<idx_t> order) {
	Schedule s;
	s.order = std::move(order);
	double clock = 0;
	idx_t previous = 0; // virtual start
	for (auto job : s.order) {
		clock += inst.SetupCost(previous, job + 1) + inst.processing[job];
		const double lateness = clock - inst.due[job];
		if (lateness > 0) {
			s.total_weighted_tardiness += inst.priority[job] * lateness;
		}
		previous = job + 1;
	}
	s.makespan = clock;
	return s;
}

//! Earliest due date. The textbook rule; optimal for maximum lateness
//! with no setups, and it ignores both priority and setup entirely.
Schedule EarliestDueDate(const Instance &inst) {
	vector<idx_t> order(inst.n);
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(),
	                 [&](idx_t a, idx_t b) { return inst.due[a] < inst.due[b]; });
	return Evaluate(inst, std::move(order));
}

//! Weighted shortest processing time. Ignores due dates, so it is strong
//! when everything is late and weak when few things are.
Schedule WeightedShortestProcessing(const Instance &inst) {
	vector<idx_t> order(inst.n);
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) {
		const double ra = inst.processing[a] > 0 ? inst.priority[a] / inst.processing[a]
		                                         : std::numeric_limits<double>::max();
		const double rb = inst.processing[b] > 0 ? inst.priority[b] / inst.processing[b]
		                                         : std::numeric_limits<double>::max();
		return ra > rb;
	});
	return Evaluate(inst, std::move(order));
}

//! Apparent Tardiness Cost with setups (ATCS): at each step pick the job
//! maximising priority/processing * exp(-slack/k1) * exp(-setup/k2).
//! Unlike EDD and WSPT it weighs due dates, priorities AND setups
//! together, which is what this objective actually trades off.
Schedule ApparentTardinessCost(const Instance &inst) {
	const double avg_p =
	    inst.n ? std::accumulate(inst.processing.begin(), inst.processing.end(), 0.0) / inst.n : 1.0;
	const double avg_s =
	    inst.setup.empty()
	        ? 1.0
	        : std::max(1e-9, std::accumulate(inst.setup.begin(), inst.setup.end(), 0.0) /
	                             static_cast<double>(inst.setup.size()));
	const double k1 = 2.0, k2 = 2.0;

	vector<bool> done(inst.n, false);
	vector<idx_t> order;
	double clock = 0;
	idx_t previous = 0;
	for (idx_t step = 0; step < inst.n; step++) {
		idx_t best = inst.n;
		double best_index = -std::numeric_limits<double>::max();
		for (idx_t j = 0; j < inst.n; j++) {
			if (done[j]) {
				continue;
			}
			const double p = std::max(1e-9, inst.processing[j]);
			const double slack = std::max(0.0, inst.due[j] - p - clock);
			const double setup = inst.SetupCost(previous, j + 1);
			const double index = (inst.priority[j] / p) * std::exp(-slack / (k1 * avg_p)) *
			                     std::exp(-setup / (k2 * avg_s));
			if (index > best_index) {
				best_index = index;
				best = j;
			}
		}
		done[best] = true;
		order.push_back(best);
		clock += inst.SetupCost(previous, best + 1) + inst.processing[best];
		previous = best + 1;
	}
	return Evaluate(inst, std::move(order));
}

//! ATCS, then a real neighbourhood: adjacent swaps, ARBITRARY-PAIR swaps
//! and RELOCATION of a single job to any other position.
//!
//! Adjacent swaps alone were far too weak. On the P6 pilot instance
//! (10 jobs, asymmetric setups) that version returned 168 against a
//! Held-Karp optimum of 60 — worse than the plain SQL an LLM writes for
//! the same problem, which is the opposite of what a vocabulary is for.
//! Relocation is what actually matters under sequence-dependent setups:
//! moving one job next to a cheap predecessor can save more than any
//! number of neighbour exchanges.
Schedule TardinessLocalSearch(const Instance &inst) {
	Schedule best = ApparentTardinessCost(inst);
	const idx_t n = best.order.size();
	bool improved = true;
	while (improved) {
		improved = false;
		// Swap any pair, not just neighbours.
		for (idx_t i = 0; i < n && !improved; i++) {
			for (idx_t j = i + 1; j < n; j++) {
				auto candidate = best.order;
				std::swap(candidate[i], candidate[j]);
				auto trial = Evaluate(inst, std::move(candidate));
				if (trial.total_weighted_tardiness < best.total_weighted_tardiness - 1e-12) {
					best = std::move(trial);
					improved = true;
					break;
				}
			}
		}
		// Relocate one job to every other position.
		for (idx_t i = 0; i < n && !improved; i++) {
			for (idx_t j = 0; j < n; j++) {
				if (i == j) {
					continue;
				}
				auto candidate = best.order;
				const auto job = candidate[i];
				candidate.erase(candidate.begin() + static_cast<int64_t>(i));
				candidate.insert(candidate.begin() + static_cast<int64_t>(j), job);
				auto trial = Evaluate(inst, std::move(candidate));
				if (trial.total_weighted_tardiness < best.total_weighted_tardiness - 1e-12) {
					best = std::move(trial);
					improved = true;
					break;
				}
			}
		}
	}
	return best;
}

//! The PROVEN optimum, by dynamic programming over (scheduled set, last
//! job) keeping a PARETO FRONTIER of (elapsed time, cost) per state.
//!
//! The frontier is the whole point. A plain Held-Karp that stores only the
//! cheapest way to reach (set, last) is WRONG here: with
//! sequence-dependent setups the elapsed clock depends on the path taken,
//! not just on which jobs are done, so a costlier-but-earlier prefix can
//! beat a cheaper-but-later one on everything that follows. The first
//! version of this function did exactly that and returned 91 on the P6
//! pilot instance while the local search returned 60 — an "exact" solver
//! losing to a heuristic, which is how the bug was caught.
//!
//! A pair (t1,c1) dominates (t2,c2) when t1 <= t2 and c1 <= c2: it is
//! never later and never dearer, so nothing reachable from the second is
//! better than from the first. The comparison is EXACT, with no tolerance:
//! IEEE addition and max are monotone, so t1 <= t2 stays t1 + x <= t2 + x
//! after every later step, and with priorities >= 0 the added cost
//! w * max(0, t - d) is monotone in t too. So the DP returns the minimum over
//! every order of the tardiness Evaluate computes for it, in the same
//! floating-point operations, and a heuristic order that equals it is optimal
//! to the last bit. (An earlier 1e-12 tolerance could drop a label that was
//! better by less than that, and so overstate the optimum.)
static constexpr idx_t SCHEDULE_EXACT_MAX_JOBS = 14;

//! Run the Pareto DP. Returns false, leaving *out untouched, when more than
//! label_budget labels would be stored (0 means no budget).
bool ParetoSchedule(const Instance &inst, idx_t label_budget, Schedule *out) {
	const idx_t n = inst.n;
	if (n == 0) {
		*out = Evaluate(inst, {});
		out->proven = true;
		return true;
	}
	struct Label {
		double time;
		double cost;
		idx_t prev_last; // job index of the predecessor, n for "none"
		idx_t prev_idx;  // index into the predecessor state's label list
	};
	const idx_t full = idx_t(1) << n;
	vector<vector<vector<Label>>> lab(full, vector<vector<Label>>(n));
	idx_t stored = 0;

	for (idx_t j = 0; j < n; j++) {
		const double t = inst.SetupCost(0, j + 1) + inst.processing[j];
		lab[idx_t(1) << j][j].push_back(
		    Label {t, inst.priority[j] * std::max(0.0, t - inst.due[j]), n, 0});
		stored++;
	}
	// Insert a candidate, discarding it if dominated and evicting anything
	// it dominates. Keeps each frontier small in practice.
	auto offer = [&stored](vector<Label> &frontier, const Label &cand) {
		for (const auto &l : frontier) {
			if (l.time <= cand.time && l.cost <= cand.cost) {
				return;
			}
		}
		const auto before = frontier.size();
		frontier.erase(std::remove_if(frontier.begin(), frontier.end(),
		                              [&](const Label &l) {
			                              return cand.time <= l.time && cand.cost <= l.cost;
		                              }),
		               frontier.end());
		stored -= before - frontier.size();
		frontier.push_back(cand);
		stored++;
	};

	for (idx_t mask = 1; mask < full; mask++) {
		for (idx_t last = 0; last < n; last++) {
			if (!(mask >> last & 1) || lab[mask][last].empty()) {
				continue;
			}
			for (idx_t li = 0; li < lab[mask][last].size(); li++) {
				const Label base = lab[mask][last][li];
				for (idx_t nxt = 0; nxt < n; nxt++) {
					if (mask >> nxt & 1) {
						continue;
					}
					// Same association as Evaluate (clock += setup + processing),
					// so the DP's cost of an order is Evaluate's to the last bit.
					const double t =
					    base.time + (inst.SetupCost(last + 1, nxt + 1) + inst.processing[nxt]);
					const double c =
					    base.cost + inst.priority[nxt] * std::max(0.0, t - inst.due[nxt]);
					offer(lab[mask | (idx_t(1) << nxt)][nxt], Label {t, c, last, li});
				}
			}
			if (label_budget && stored > label_budget) {
				return false;
			}
		}
	}

	idx_t best_last = 0, best_idx = 0;
	double best_cost = std::numeric_limits<double>::infinity();
	for (idx_t j = 0; j < n; j++) {
		for (idx_t i = 0; i < lab[full - 1][j].size(); i++) {
			if (lab[full - 1][j][i].cost < best_cost) {
				best_cost = lab[full - 1][j][i].cost;
				best_last = j;
				best_idx = i;
			}
		}
	}
	vector<idx_t> order;
	idx_t mask = full - 1, cur = best_last, idx = best_idx;
	while (cur != n) {
		order.push_back(cur);
		const Label &l = lab[mask][cur][idx];
		const idx_t pl = l.prev_last, pi = l.prev_idx;
		mask ^= (idx_t(1) << cur);
		cur = pl;
		idx = pi;
	}
	std::reverse(order.begin(), order.end());
	*out = Evaluate(inst, std::move(order));
	out->proven = true;
	return true;
}

Schedule ExactSchedule(const Instance &inst) {
	const idx_t n = inst.n;
	if (n > SCHEDULE_EXACT_MAX_JOBS) {
		// Like sequence_exact, knapsack_md_exact and pack_vector_exact: a 'refused' row, not an error, so a
		// schedule_by over many groups still answers the groups within the limit.
		Schedule s;
		s.refused = true;
		return s;
	}
	Schedule s;
	ParetoSchedule(inst, 0, &s);
	return s;
}

Schedule BestOfSchedule(const Instance &inst) {
	auto best = TardinessLocalSearch(inst);
	// Deliberately NOT calling ExactSchedule here: best_of must stay usable
	// at any size, and silently going exponential past some hidden
	// threshold is exactly the kind of surprise this library should not
	// ship. A caller who wants the optimum asks for it by name.
	for (auto candidate : {ApparentTardinessCost(inst), EarliestDueDate(inst),
	                       WeightedShortestProcessing(inst)}) {
		if (candidate.total_weighted_tardiness < best.total_weighted_tardiness) {
			best = candidate;
		}
	}
	return best;
}

//! Up to this many jobs the heuristic members' bound is the proven optimum:
//! they run the Pareto DP above to certify their own order. Measured on
//! random instances (one thread, release build): about 0.3 ms per call at
//! 8 jobs, 2 ms at 10, 14 ms at 12 and 110 ms at 14, against 0.06 ms for
//! local_search at 10 jobs. 10 keeps the certificate within a few ms; past it
//! the DP would dominate every heuristic call by orders of magnitude.
static constexpr idx_t SCHEDULE_BOUND_EXACT_MAX_JOBS = 10;
//! A Pareto frontier can grow on adversarial data; past this many stored
//! labels (about 8 MB) the DP is abandoned and the relaxation below is the
//! bound. A label count, not a clock, so the answer is deterministic.
static constexpr idx_t SCHEDULE_BOUND_LABEL_BUDGET = idx_t(1) << 18;

//! A lower bound on total weighted tardiness, NAN when a priority or a setup is
//! negative (both arguments below need them >= 0). The bound is the larger of
//! two valid bounds:
//!
//! (1) The setup-free RELAXATION. Every job j has exactly one predecessor
//! (another job or the start), and the clock only moves forward (setups and
//! processing are >= 0), so j finishes no earlier than r_j = its cheapest
//! incoming setup over every possible predecessor + its processing time; its
//! weighted tardiness is at least w_j * max(0, r_j - d_j), since w_j >= 0 and
//! max(0, . - d_j) is nondecreasing. Summed over jobs that bounds every order.
//! The order's makespan is the sum over jobs of (its actual incoming setup +
//! processing) >= C = the sum of every r_j, and the LAST job, whichever it is,
//! finishes at the makespan: so the bound is the sum of the per-job terms plus
//! the smallest extra any job would add by finishing at C instead of r_j. It
//! ignores how jobs delay each other through setups, so it is often 0.
//!
//! (2) For at most SCHEDULE_BOUND_EXACT_MAX_JOBS jobs, with priorities >= 0,
//! the OPTIMUM itself from ParetoSchedule (exact by the argument there), unless
//! the label budget is hit. The optimum is trivially a lower bound on every
//! order, and the heuristic's order is one of them, so a heuristic that meets
//! it is certified 'exact'.
double TardinessLowerBound(const Instance &inst) {
	const idx_t n = inst.n;
	for (auto w : inst.priority) {
		if (w < 0) {
			return NAN;
		}
	}
	for (auto x : inst.setup) {
		if (x < 0) {
			return NAN;
		}
	}
	vector<double> release(n), single(n);
	double makespan = 0, total = 0;
	for (idx_t j = 0; j < n; j++) {
		double cheapest = std::numeric_limits<double>::infinity();
		for (idx_t i = 0; i <= n; i++) {
			if (i != j + 1) {
				cheapest = std::min(cheapest, inst.SetupCost(i, j + 1));
			}
		}
		release[j] = cheapest + inst.processing[j];
		makespan += release[j];
		single[j] = inst.priority[j] * std::max(0.0, release[j] - inst.due[j]);
		total += single[j];
	}
	double last = std::numeric_limits<double>::infinity();
	for (idx_t j = 0; j < n; j++) {
		last = std::min(last, inst.priority[j] * std::max(0.0, makespan - inst.due[j]) - single[j]);
	}
	double bound = total + (n ? std::max(0.0, last) : 0.0);
	if (n <= SCHEDULE_BOUND_EXACT_MAX_JOBS) {
		Schedule optimum;
		if (ParetoSchedule(inst, SCHEDULE_BOUND_LABEL_BUDGET, &optimum)) {
			// The optimum is the max of every valid bound; the relaxation is
			// <= it in exact arithmetic, so taking the max would only import
			// the relaxation's rounding.
			bound = optimum.total_weighted_tardiness;
		}
	}
	return bound;
}

vector<double> ReadList(Vector &v, idx_t count, idx_t row, const char *what, idx_t expect) {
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
			throw InvalidInputException("%s entry %llu is NULL — a NULL cannot be compared, "
			                            "so that job would be silently unschedulable",
			                            what, static_cast<uint64_t>(i));
		}
		const double x = values[ci];
		if (!std::isfinite(x)) {
			throw InvalidInputException("%s entry %llu is %f — values must be finite; a "
			                            "non-finite value silently defeats every comparison",
			                            what, static_cast<uint64_t>(i), x);
		}
		out.push_back(x);
	}
	return out;
}

} // namespace

static void AddSchedulingFunction(ExtensionLoader &loader, const string &name,
                                  Schedule (*fn)(const Instance &), const string &description,
                                  const string &example, const string &alias_of) {
	auto return_type = StructWithCertificate({{"order", LogicalType::LIST(LogicalType::BIGINT)},
	                                          {"total_weighted_tardiness", LogicalType::DOUBLE},
	                                          {"makespan", LogicalType::DOUBLE}});
	ScalarFunction function(
	    duckdb_compat::FunctionName(name),
	    {LogicalType::LIST(LogicalType::DOUBLE), LogicalType::LIST(LogicalType::DOUBLE),
	     LogicalType::LIST(LogicalType::DOUBLE), LogicalType::LIST(LogicalType::DOUBLE),
	     LogicalType::BIGINT},
	    return_type, [fn, name](DataChunk &args, ExpressionState &, Vector &result) {
#ifdef ANOFOX_TELEMETRY_ENABLED
		    PostHogTelemetry::Instance().RecordFunctionCall(name);
#endif
		    const idx_t count = args.size();
		    result.SetVectorType(VectorType::FLAT_VECTOR);
		    UnifiedVectorFormat n_data;
		    duckdb_compat::ToUnifiedFormat(args.data[4], count, n_data);
		    auto n_vals = UnifiedVectorFormat::GetData<int64_t>(n_data);

		    auto &entries = StructVector::GetEntries(result);
		    auto &order_vec = duckdb_compat::StructChild(entries[0]);
		    auto order_out = duckdb_compat::FlatData<list_entry_t>(order_vec);
		    auto twt_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[1]));
		    auto mk_out = duckdb_compat::FlatData<double>(duckdb_compat::StructChild(entries[2]));
		    idx_t offset = 0;

		    for (idx_t row = 0; row < count; row++) {
			    const auto ni = n_data.sel->get_index(row);
			    if (!n_data.validity.RowIsValid(ni)) {
				    FlatVector::SetNull(result, row, true);
				    order_out[row].offset = offset;
				    order_out[row].length = 0;
				    twt_out[row] = 0;
				    mk_out[row] = 0;
				    continue;
			    }
			    const int64_t n_signed = n_vals[ni];
			    if (n_signed < 0) {
				    throw InvalidInputException("job count must be >= 0, got %lld",
				                                static_cast<long long>(n_signed));
			    }
			    Instance inst;
			    inst.n = static_cast<idx_t>(n_signed);
			    inst.processing = ReadList(args.data[0], count, row, "processing_times", inst.n);
			    inst.due = ReadList(args.data[1], count, row, "due_dates", inst.n);
			    inst.priority = ReadList(args.data[2], count, row, "priorities", inst.n);
			    inst.setup =
			        ReadList(args.data[3], count, row, "setup matrix", (inst.n + 1) * (inst.n + 1));
			    for (idx_t i = 0; i < inst.n; i++) {
				    if (inst.processing[i] < 0) {
					    throw InvalidInputException(
					        "job %llu has processing time %f — must be >= 0; a negative "
					        "duration would let the clock run backwards",
					        static_cast<uint64_t>(i + 1), inst.processing[i]);
				    }
				    if (inst.priority[i] < 0) {
					    throw InvalidInputException(
					        "job %llu has priority %f — must be >= 0; a negative priority rewards "
					        "lateness, which makes schedule_exact's pruning unsound",
					        static_cast<uint64_t>(i + 1), inst.priority[i]);
				    }
			    }
			    for (idx_t k = 0; k < inst.setup.size(); k++) {
				    if (inst.setup[k] < 0) {
					    throw InvalidInputException(
					        "setup matrix entry %llu is %f — must be >= 0; a negative setup time "
					        "would let the clock run backwards",
					        static_cast<uint64_t>(k + 1), inst.setup[k]);
				    }
			    }

			    const auto s = inst.n == 0 ? Schedule {} : fn(inst);
			    if (s.refused) {
				    order_out[row].offset = offset;
				    order_out[row].length = 0;
				    for (idx_t k = 0; k < 3; k++) {
					    FlatVector::SetNull(duckdb_compat::StructChild(entries[k]), row, true);
				    }
				    PutCertificate(entries, row, Certificate::Refused());
				    continue;
			    }
			    twt_out[row] = s.total_weighted_tardiness;
			    mk_out[row] = s.makespan;
			    order_out[row].offset = offset;
			    order_out[row].length = s.order.size();
			    ListVector::Reserve(order_vec, offset + s.order.size());
			    auto child = duckdb_compat::FlatData<int64_t>(ListVector::GetEntry(order_vec));
			    for (idx_t i = 0; i < s.order.size(); i++) {
				    // 1-based, the SQL convention: jobs[order[i]] is the i-th job to run.
				    child[offset + i] = static_cast<int64_t>(s.order[i] + 1);
			    }
			    offset += s.order.size();
			    if (s.proven || inst.n == 0) {
				    PutCertificate(entries, row, Certificate::Exact(s.total_weighted_tardiness));
			    } else {
				    PutCertificate(entries, row,
				                   CertifyMinimum(s.total_weighted_tardiness, TardinessLowerBound(inst)));
			    }
		    }
		    duckdb_compat::MutableValidity(ListVector::GetEntry(order_vec)).SetAllValid(offset);
		    ListVector::SetListSize(order_vec, offset);
		    FinishResult(args, result);
	    });

	RegisterScalarOrAlias(loader, std::move(function), description, example, alias_of,
	                      {"processing_times", "due_dates", "priorities", "setup_matrix", "n_jobs"}, {"optimize", "scheduling"});
}

static void AddSchedulingFamily(ExtensionLoader &loader, const string &short_name,
                                Schedule (*fn)(const Instance &), const string &description,
                                const string &example) {
	const string canonical = "anofox_optimize_" + short_name;
	AddSchedulingFunction(loader, canonical, fn, description, "anofox_optimize_" + example, "");
	AddSchedulingFunction(loader, "opt_" + short_name, fn, description, "opt_" + example, canonical);
}

void RegisterSchedulingFunctions(ExtensionLoader &loader) {
	const string shape =
	    " Takes processing_times, due_dates and priorities (one per job) plus the "
	    "setup matrix flattened ROW-MAJOR over n+1 rows, where index 0 is the VIRTUAL "
	    "START: setup[i*(n+1)+j] is the cost of running job j-1 after job i-1, and row "
	    "0 is the cost of running a job first. Returns a 1-based job order (jobs[order[i]] is the i-th job to run), the total "
	    "priority-weighted tardiness of that order, and its makespan. The result ends with guarantee, "
	    "bound and gap on total_weighted_tardiness: bound is a LOWER bound. Processing times, priorities and setup "
	    "times must be >= 0 (a negative one is an error). With at most " + std::to_string(SCHEDULE_BOUND_EXACT_MAX_JOBS) +
	    " jobs it is the PROVEN OPTIMUM: every member runs schedule_exact's dynamic program to certify its "
	    "own order (it still returns that order), which costs about 2 ms per call at 10 jobs, far more than "
	    "the dispatch rules themselves. Above that (or if the program's label budget runs out) it is a "
	    "relaxation: each job finishes no earlier than its cheapest incoming setup plus its processing "
	    "time, and the last job no earlier than the sum of those over all jobs. The relaxation ignores how "
	    "jobs delay each other through setups, so it is often 0 and then every gap reads 1: a large gap "
	    "need not mean a poor order. gap = (total_weighted_tardiness - bound) / "
	    "max(total_weighted_tardiness, 1). guarantee is 'heuristic', or 'exact' when the order meets the "
	    "bound (always for schedule_exact).";
	const string ex = "([10.0,10.0],[20.0,5.0],[1.0,3.0],[5.0,5.0,5.0,0.0,2.0,2.0,0.0,2.0,2.0], 2)";

	AddSchedulingFamily(loader, "schedule_edd", EarliestDueDate,
	                    "Sequences jobs by EARLIEST DUE DATE. The textbook rule and optimal "
	                    "for maximum lateness without setups, but it ignores priorities and "
	                    "setup costs entirely, so it can be poor on weighted tardiness." + shape,
	                    "schedule_edd" + ex);
	AddSchedulingFamily(loader, "schedule_wspt", WeightedShortestProcessing,
	                    "Sequences jobs by WEIGHTED SHORTEST PROCESSING TIME "
	                    "(priority/processing, descending). Strong when nearly everything "
	                    "will be late, weak when only a few jobs are, because it ignores due "
	                    "dates and setups." + shape,
	                    "schedule_wspt" + ex);
	AddSchedulingFamily(loader, "schedule_atcs", ApparentTardinessCost,
	                    "Sequences jobs by APPARENT TARDINESS COST WITH SETUPS: at each step "
	                    "picks the job maximising priority/processing, discounted by its "
	                    "slack and by the setup needed to switch to it. Unlike EDD and WSPT "
	                    "it weighs due dates, priorities AND setups together, which is what "
	                    "this objective actually trades off." + shape,
	                    "schedule_atcs" + ex);
	AddSchedulingFamily(loader, "schedule_exact", ExactSchedule,
	                    "The PROVEN OPTIMUM by Held-Karp dynamic programming over (scheduled "
	                    "set, last job). Weighted tardiness with sequence-dependent setups is "
	                    "NP-hard, so this is exponential: it REFUSES more than " +
	                        std::to_string(SCHEDULE_EXACT_MAX_JOBS) +
	                        " jobs: guarantee 'refused' and every other field NULL, rather than running for ""hours. Use it to check how far a heuristic really is on a small "
	                    "instance." + shape,
	                    "schedule_exact" + ex);
	AddSchedulingFamily(loader, "schedule_local_search", TardinessLocalSearch,
	                    "Sequences by ATCS and then improves with two moves while they reduce "
	                    "weighted tardiness: swapping ANY two jobs, and RELOCATING one job to "
	                    "any other position (under sequence-dependent setups, moving a job next "
	                    "to a cheap predecessor is the move that matters). Slower than the "
	                    "dispatch rules and usually better than any of them alone, but a local "
	                    "optimum, not a proven one." + shape,
	                    "schedule_local_search" + ex);
	AddSchedulingFamily(loader, "schedule_best_of", BestOfSchedule,
	                    "Runs every HEURISTIC scheduling member (local_search, atcs, edd, wspt) "
	                    "and returns whichever had the lowest total weighted tardiness. Costs "
	                    "the sum of the parts and never loses to any of them. It deliberately "
	                    "does NOT use schedule_exact's order, so it stays usable at any size and "
	                    "CAN lose to it: for at most " +
	                        std::to_string(SCHEDULE_EXACT_MAX_JOBS) +
	                        " jobs, call schedule_exact for the proven optimum (with at most " +
	                        std::to_string(SCHEDULE_BOUND_EXACT_MAX_JOBS) +
	                        " its bound already IS that optimum, so a gap above 0 there means "
	                        "best_of lost to it)." + shape,
	                    "schedule_best_of" + ex);
}

} // namespace duckdb
