# Complexity and Limits

> What is exact, what is heuristic, what will refuse to run, and where the
> real ceilings are.

## Exact vs heuristic

Four combinatorial functions can return a proven optimum: `schedule_exact`,
which refuses what it cannot solve, `sequence_exact`, which refuses above 15
jobs, `sequence_best_of`, which runs `sequence_exact` up to 15 jobs, and
`knapsack_best_of` (alias `knapsack_exact`), only when its dynamic program ran. The LP/MIP-backed
members below prove optimality through HiGHS, within their limits and the time
limit ([LP/MIP families](06-lp-mip-families.md)).

| Function | Guarantee | Cost | Limit |
|---|---|---|---|
| `knapsack_best_of` (alias `knapsack_exact`) | where the DP runs: proven optimum for weights and capacity that are decimals of at most six places (tonnes to the gram) when the table at that unit is within the limits and the answer passes the re-check by the item-order sum in doubles; other weights (1/3, nine decimals, or six decimals whose table would pass a limit) are rounded up to 0.0001 for the DP and then carry no optimality guarantee, and decimal ones such as 0.1 can fall short (fits means summed in doubles, so 0.1 + 0.2 > 0.3) | O(n · capacity) | the DP runs up to **50 million cells** and within `anofox_optimize_knapsack_max_memory` (default `'512MB'`, `'64MB'` in DuckDB-Wasm); past them, the best greedy answer, labelled `'heuristic'` with the Dantzig bound |
| `schedule_exact` | proven optimum | exponential | above **14 jobs** returns `guarantee = 'refused'`, every other field NULL |
| `sequence_exact` | proven optimum, symmetric or one-way setups | O(2ⁿ · n²) time, 2ⁿ · n states | above **15 jobs** returns `guarantee = 'refused'`, every other field NULL |
| `sequence_best_of` | proven optimum up to 15 jobs (it runs `sequence_exact`) | as `sequence_exact`, then the heuristics | above 15 jobs the best heuristic, `'heuristic'` |
| `mckp_exact` | proven optimum | DP O(options · budget) with one budget and whole-number costs; else a MIP | DP up to 20 million unit·budget cells; MIP refused above **20000 options** |
| `mckp_lp_rounding` | none unless it meets the LP bound | one LP | refused above **100000 options** |
| `lotsize_exact` | proven optimum (for the sample of scenarios given) | MIP | refused above **5000 variables** |
| `transport_lp` | proven optimum, fractional flows | one LP per objective stage | refused above **100000 lanes**, and with `single_source` |
| `transport_mip` | proven optimum, whole units | MIP | refused above **20000 columns** (lanes, twice with `single_source`) |
| `knapsack_md_exact` | proven optimum | MIP | refused above **100 items** |
| `pack_vector_exact` | proven optimum when it meets the bound or finishes | MIP | refused above **40 items** |

Every solver call also stops at `anofox_optimize_time_limit` (10 s, 5 s in
DuckDB-Wasm) and, for a MIP, at `anofox_optimize_mip_gap`. It then returns its
incumbent as `'feasible'`, with the solver's bound and gap when it has them
(`transport_mip` has none). `pack_vector_exact` returns `first_fit_decreasing`'s
packing, labelled `'heuristic'`, when the solver found nothing better.

Past the limits `knapsack_best_of` returns its best greedy answer without
raising, and the result says so: `guarantee` is `'heuristic'` and `bound` the
Dantzig (LP relaxation) bound. `knapsack_exact` used to raise there instead; it
is now an alias of `knapsack_best_of`, because inside the limits the two always
returned the same value.

Every result carries that certificate: `guarantee`, `bound` and `gap` end each
scalar result and come right before `row_order` in each long form. Everything
else is heuristic, with a simple proven bound where one is cheap:

| Family | `bound` (on the primary objective) |
|---|---|
| pack | L1: `ceil(sum of sizes / capacity)` bins |
| wave | the fractional relaxation of the priority-weighted mean wave (orders split across waves, highest priority per unit first) |
| knapsack | Dantzig: the LP relaxation of total value |
| sequence | the cheapest incoming setups less the largest (or likewise outgoing), whichever is larger (the heuristic members; `exact` and `best_of` up to 15 jobs report bound = total_setup) |
| schedule | with at most 10 jobs the proven optimum (each member runs `schedule_exact`'s dynamic program to certify its own order, about 2 ms per call at 10 jobs); above that, each job's cheapest incoming setup plus processing time against its due date, the last job against the sum of those (a makespan bound), which ignores how setups delay later jobs and is often 0 (negative priorities and setup times are rejected) |
| assortment, portfolio | none (NULL) |
| mckp, knapsack_md | the LP relaxation's value (the MIP's bound when the MIP ran) |
| lotsize | the LP relaxation of total cost (the MIP's bound for `exact`): weak, because a fractional setup is cheap |
| transport | the LP optimum of the stage's objective: total cost, priority-weighted delivery or minimum fill |
| pack_vector | the largest over dimensions of `ceil(total size / capacity)`; ignores how dimensions interact |

A heuristic answer that meets its bound is reported `'exact'`. Otherwise the
gap is only an upper estimate: these bounds are weak exactly where problems
are hard (packing with many items over half a bin, schedules whose due dates
are tight together), so a large gap can be the bound's fault. Some members
also have known worst-case ratios — `first_fit_decreasing` never exceeds
`11/9 · OPT + 6/9` bins — but a ratio is not an optimum either.

The practical consequence: **a heuristic result with a gap tells you how far
it can be from optimal, not how far it is.** Use the exact solver on a
scaled-down instance, or a sharper bound you can compute yourself. See
[Validating Results](../guides/04-validating-results.md).

## Two different meanings of "too big"

**Knapsack's cost scales with capacity, not item count.** `knapsack_best_of` on
60 items with capacity 1,000 is instant. The same 60 items with capacity
1,000,000,000 is not, because the DP table is indexed by capacity. If your
capacity is a large continuous quantity, scale your units down — capacity in
pallets rather than grams. Each decimal place in the weights multiplies the
table by ten: tonnes to the gram (six places) are proven only while items ×
capacity in grams stays within the limits. Past the limits `knapsack_best_of` returns its best
greedy answer, labelled `'heuristic'`.
`knapsack_by`'s default (`best_of`) pays the DP's cost once per group.

**Scheduling's cost scales with job count.** `schedule_exact` explores states
over subsets of jobs, so cost roughly doubles per additional job regardless of
the numbers involved.

**Sequencing's cost scales with job count too.** `sequence_exact` is the same
state space without the frontier, so it stops at 15 (below).

This is the difference between *weakly* and *strongly* NP-hard, and it is the
reason one exact solver is practical at 60 items while the other stops at 14.

## Why `sequence_exact` stops at 15

Sequencing with setups is an asymmetric travelling-salesman path: no clock, so
the textbook Held-Karp is correct and one cost per (set, last job) suffices.
At 15 jobs that is `2¹⁵ · 15` = 491,520 states, about 4.4 MB (an 8-byte cost
and a 1-byte predecessor each), and 7.4 million transitions: milliseconds
natively, well under a second in DuckDB-Wasm. Every further job doubles both;
20 jobs would need 168 MB, too much for a browser tab. Above 15 it returns
`guarantee = 'refused'` with every other field NULL rather than raising, so a
query over many groups still answers the ones within the limit, and
`sequence_best_of` falls back to its heuristics there.

The heuristics are the reason the exact member exists. With **one-way**
setups (light-to-dark colour changes, allergen clean-downs) 2-opt is blind:
reversing a segment runs every setup inside it backwards, so most moves pay
the expensive direction. The best of the three heuristics was measured at
1.34x to 2.2x the optimum in 13 of 36 asymmetric variants;
`examples/sequencing/` has a paint line where it is 130 minutes against 59.

## Why `schedule_exact` stops at 14 and not 20

A textbook Held-Karp keeps one state per (set, last job): `2ⁿ · n`, which is
tolerable to about 20. This implementation keeps a **Pareto frontier** of
`(time, cost)` labels per state instead, because with sequence-dependent
setups the elapsed clock depends on the path taken and one label per state is
simply wrong — see
[Sequencing and Scheduling](03-sequencing-and-scheduling.md).

Correctness costs memory. Each state holds every non-dominated trade-off, so
the frontier width multiplies the state count. 14 is where that stays
comfortable; the function refuses beyond rather than degrading into a long
silence.

## Complexity by family

| Family | Member | Time | Notes |
|---|---|---|---|
| `pack_*` | `next_fit` | O(n) | single pass |
| | `*_fit_decreasing` | O(n log n + n·b) | b = bins opened |
| | `bin_completion` | higher | searches combinations per bin |
| | `local_search` | O(n²) per improving pass | |
| `knapsack_*` | `greedy_*` | O(n log n) | |
| | `exact` | O(n · capacity) | pseudo-polynomial |
| `wave_*` | all | O(n log n) | ranking rules |
| `sequence_*` | `nearest_neighbour` | O(n²) | |
| | `two_opt` | O(n²) per improving pass | weak on one-way setups |
| | `exact` | O(2ⁿ · n²) | ≤ 15 jobs; `best_of` runs it up to 15 |
| `schedule_*` | `edd`, `wspt` | O(n log n) | ignore setups |
| | `atcs` | O(n²) | evaluates all candidates per step |
| | `local_search` | O(n²) evaluations per pass, each O(n) | swaps + relocation |
| | `exact` | exponential | ≤ 14 jobs |
| `assortment_*` | `top_margin` | O(n log n) | |
| | `greedy_marginal` | O(k · n · objective) | objective itself is O(n²) |
| | `local_search` | O(n²) objective evaluations per pass | |
| `portfolio_*` | `top_return` | O(n log n) | |
| | `*_optimized`, `greedy_sharpe` | O(k² · iterations) per candidate set | projected gradient |
| `mckp_*` | `greedy_incremental` | O(n log n), plus one LP for the bound | n = options |
| | `lp_rounding` | one LP + O(n) repair | |
| | `exact` | DP O(units · budget) or MIP (exponential worst case) | |
| `lotsize_*` | `lot_for_lot` | O(items · periods), plus one LP for the bound | |
| | `silver_meal_capacitated` | O(items · periods²), plus one LP for the bound | items planned one at a time |
| | `exact` | MIP | grows with items × periods × scenarios |
| `transport_*` | `proportional`, `priority_fill` | O(lanes log lanes), plus one LP per objective stage for the bound | bound NULL above 100000 lanes |
| | `lp`, `mip` | one LP / MIP per objective stage | |
| `knapsack_md_*` | `greedy_dominant`, `greedy_surrogate` | O(n log n · d) (surrogate: plus one LP) | d = dimensions |
| | `exact` | MIP | ≤ 100 items |
| `pack_vector_*` | `next_fit` | O(n · d) | |
| | `first_fit_decreasing` | O(n log n + n · b · d) | |
| | `exact` | MIP | ≤ 40 items |

The quadratic objectives (`assortment_*`, `portfolio_*`) are the ones to
watch: each *evaluation* is already O(n²) or O(k²), and local search performs
many of them. These families are comfortable in the hundreds of items, not
the millions.

## Numeric behaviour

**Ties.** Improvement loops require a strict improvement of more than `1e-12`
before accepting a move, so they terminate on plateaus rather than cycling
between equal-scoring solutions.

**Degenerate inputs.** Zero-variance portfolios return a Sharpe of 0 rather
than dividing by zero. Empty inputs return empty results rather than
erroring — an empty shelf recaptures nothing, an empty packing uses no bins.

**Rejected inputs.** Negative or non-finite sizes, substitution rates outside
[0,1], and duplicate matrix cells all raise. Each of these produced a
confidently wrong answer before it was rejected, which is why they raise
rather than being clamped: a clamped input silently answers a different
question than the one you asked.

## Choosing under a time budget

| Budget | Approach |
|---|---|
| Interactive, large input | the single greedy member |
| Interactive, moderate input | `best_of` |
| Batch, moderate input | `best_of`, then `*_exact` on a scaled-down instance to measure the gap |
| You need a guarantee | `schedule_exact`, or `knapsack_best_of` within its DP limits |

If you need a guarantee outside those limits, this library cannot give it to
you, and the honest answer is a dedicated MIP solver.
