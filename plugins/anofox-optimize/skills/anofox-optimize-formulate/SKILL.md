---
name: anofox-optimize-formulate
description: >
  Turning a business decision into the right anofox_optimize DuckDB function
  family and member: loading pallets, cartons or orders onto the fewest trucks
  / containers / bins; releasing pick waves; choosing which projects,
  shipments or items fit a budget or capacity (capital allocation); the
  production sequence on a line to cut changeover or cleaning time; scheduling
  jobs against due dates with setup times (late orders, tardiness); shelf
  assortment, range review, SKU rationalization or delisting (products that
  cannibalize each other versus delisted demand that moves to the products
  that stay); picking assets with a holding limit; one option per unit under
  budgets (marketing mix, capex levels); capacitated lot sizing and production
  planning (setups, BOM, demand scenarios); allocating scarce supply to
  customers over lanes; packing or selecting under several capacities at once
  (weight and volume, CPU and RAM). Use when a user describes such a decision
  in business terms, asks which approach or family fits, or must choose the
  assortment model (demand_on_delist 'cannibalize' or 'recapture') or between
  sequence and schedule.
version: 2026.12.09
user-invocable: false
---

# Anofox Optimize — Formulate the Decision

**Extension:** `anofox_optimize` v2026.12.09 | **DuckDB:** v1.5.6 / v2.0.1 | **Dual naming:** `anofox_optimize_*` and `opt_*` (true aliases, same description)

From "here is my problem" to "this family, this member". Families are named
after the *shape* of the decision, not the industry: a hospital allocating
theatre slots and a factory sequencing a press line are the same problem.

## Critical gotchas

1. **Assortment has two models with opposite economics, and the call must
   name one.** `demand_on_delist := 'cannibalize'` scores cannibalization
   among the *listed* products; `'recapture'` scores demand handed over by the
   *delisted* ones. Nothing in the data says which one is meant, so the
   argument is required (fifth argument of every `opt_assortment_*` member,
   `demand_on_delist :=` in `opt_assortment_by`) and has no default.
   Optimizing one while being judged on the other is worse than not
   optimizing: a live search did exactly that in 6 of 6 runs, when the two
   were separate families, and scored 1433 where a trivial top-margin ranking
   scored 1741 and the optimum was 3888. **Ask the user: when a product is
   dropped, does its demand disappear, or move to the products that stay?**
   Moves → `'recapture'`. Do not pick a value just to get past the error. The
   former `assortment_recapture_*` family is `'recapture'` now.
2. **Sequencing is not scheduling.** `sequence_*` minimizes total changeover
   and knows nothing about due dates. `schedule_*` minimizes
   priority-weighted tardiness with sequence-dependent setups. With due dates,
   `sequence_*` returns an efficient order that misses them, so `sequence_by`
   refuses data with a `due`, `due_date` or `deadline` column and names
   `schedule_by`. `ignore_due := true` is for when the user confirms the due
   dates do not matter for this run, not for silencing the error.
3. **`wave_fewest_waves` optimizes the wrong objective on purpose** (number of
   waves, not the priority-weighted mean wave). It is there to show what that
   costs; do not recommend it as the answer.
4. **Everything is placed in packing, not in knapsack.** `pack_*` must put
   every item in some bin; `knapsack_*` may leave items out.
5. **Default to `best_of` for a heuristic answer.** It runs the family's
   members and returns the winner, so it cannot lose to any member it runs.
   **Scheduling's `best_of` does not run `schedule_exact`** (so it stays usable
   at any size) and can lose to it: on a 5-job instance `best_of` pays 55
   where the optimum is 47. With ≤ 14 jobs, run `schedule_exact` as well.
   Reach for another named member only for a reason from "Choosing the member".
6. **Every result says what it proves: read `guarantee`, `bound`, `gap`.**
   They end every result STRUCT and sit before `row_order` in every long
   form. Only two members are built to prove optimality, within limits:
   `schedule_exact` (≤ 14 jobs, refuses beyond) and `knapsack_best_of` /
   `knapsack_exact` (an alias), the knapsack one only when its dynamic
   program ran on exact units (weights and capacity decimals of at most six
   places, e.g. tonnes to the gram, at most 50
   million cells, within `anofox_optimize_knapsack_max_memory`). Past those
   limits it returns its best greedy answer labelled `'heuristic'`. A
   heuristic answer is `'exact'` only when it meets its family's simple bound.
   Say which when presenting a result; the limits in full are in
   `anofox-optimize-evaluate`.

## Decision shape → family

| The user says… | Shape | Family |
|---|---|---|
| "fit these cartons into as few containers / trucks / pallets as possible" | partition into groups under a capacity | `pack_*` |
| "release orders in pick waves; urgent ones early; each wave has a capacity" | partition into *ordered* groups, earlier is better | `wave_*` |
| "which shipments go on the cheap carrier", "which projects fit the budget" | subset under one capacity | `knapsack_*` |
| "in what order do we run the jobs to cut changeovers / cleaning" | permutation, cost between neighbours | `sequence_*` |
| "order the jobs so late orders are minimized, setups depend on what ran before" | permutation, due dates and setups | `schedule_*` |
| "which products to keep on a k-slot shelf; similar products steal from each other" | subset of size ≤ k, items interact (cannibalization) | `assortment_*`, `'cannibalize'` |
| "we must delist down to k products; where does the delisted demand go" | subset of size ≤ k, items interact (recapture) | `assortment_*`, `'recapture'` |
| "pick at most k assets and how much of each, best risk-adjusted return" | subset of size ≤ k plus continuous weights | `portfolio_*` |
| "one spend level per region / one option per project, under one or more budgets" | one choice per unit, shared budgets | `mckp_*` |
| "how much of each item to make in which period; the oven / line is limited; setups cost" | quantities per item and period under capacity (optionally a BOM, demand scenarios) | `lotsize_*` |
| "supply is short; which plant ships how much to which customer" | flows over lanes, supply limits, unmet demand allowed | `transport_*` |
| "fits weight AND volume", "CPU AND RAM per host" | subset or packing under several capacities at once | `knapsack_md_*`, `pack_vector_*` |

Not covered: multiple machines with routing, vehicle routing with time windows,
general MIP. The LP/MIP behind `mckp_*`, `lotsize_*`, `transport_*` and the
`exact` multi-dimensional members solves only the fixed model each family
builds; users cannot add constraints. If the honest answer needs a guarantee outside the limits above,
say that a dedicated MIP solver is the right tool.

## Recipes

Each recipe shows the scalar call on literal arrays so the shape is visible;
`anofox-optimize-solve` runs the same decision over a table. Every result
STRUCT below also ends with `guarantee VARCHAR, bound DOUBLE, gap DOUBLE`,
left out of the shapes for brevity.

### Container / truck / bin loading — `pack_*`

```text
opt_pack_<member>(items DOUBLE[], capacity DOUBLE)
  -> STRUCT(bins_used BIGINT, assignment BIGINT[])   -- assignment[i] = 1-based bin of item i
```

Members: `first_fit_decreasing`, `best_fit_decreasing`, `worst_fit_decreasing`,
`next_fit` (deliberately weak), `bin_completion`, `local_search`, `best_of`.

```sql
SELECT opt_pack_best_of([448.0, 460.0, 450.0, 337.0, 340.0, 403.0], 1000.0) AS r;
```

Start with `best_of`. When items combine into exact fills (sizes that sum to
the capacity in threes), the fit rules do badly and `pack_bin_completion` can
beat them (11 bins against their 12 on the repository's triplet instance), but
it is not optimal either: the optimum there is 10. It searches pairs of
companions per bin, then tops up greedily.

### Pick-wave release — `wave_*`

```text
opt_wave_<member>(items DOUBLE[], priorities DOUBLE[], capacity DOUBLE)
  -> STRUCT(wave BIGINT[], avg_weighted_wave DOUBLE)  -- wave[i] = 1-based wave of order i
```

`items` is each order's work (lines, minutes), `priorities` its urgency.
Objective: the priority-weighted mean wave (urgent orders early). Members:
`as_given` (the order the list is given in), `priority_first`, `priority_density`, `fewest_waves`
(wrong objective, on purpose), `best_of`.

```sql
SELECT opt_wave_best_of([12.0, 30.0, 8.0, 25.0, 5.0], [5.0, 1.0, 3.0, 2.0, 4.0], 40.0) AS r;
```

### Budget / capacity selection — `knapsack_*`

```text
opt_knapsack_<member>(values DOUBLE[], weights DOUBLE[], capacity DOUBLE)
  -> STRUCT(selected BOOLEAN[], total_value DOUBLE, total_weight DOUBLE)
```

Members: `greedy_ratio`, `greedy_value` (deliberately weak), `best_of`, and
`exact`, which is an **alias of `best_of`**. When value equals weight (savings
proportional to load) the problem is subset-sum: pass the weights twice.

```sql
SELECT opt_knapsack_best_of([600.0, 520.0, 310.0, 300.0], [550.0, 450.0, 300.0, 250.0], 1000.0) AS r;
```

### Changeover order on one line — `sequence_*`

```text
opt_sequence_<member>(setup_matrix DOUBLE[], n_jobs BIGINT)
  -> STRUCT("order" BIGINT[], total_setup DOUBLE)     -- n×n row-major, setup[i*n+j] = i then j
```

The objective is an open path: any job first, the first has no setup, no
return. Setups may be one-way (asymmetric). Members: `as_given` (the order the
list is given in), `nearest_neighbour`, `two_opt`, `exact` (Held-Karp, the
proven optimum; above **15 jobs** it returns `guarantee = 'refused'` with every
other field NULL) and `best_of` (runs `exact` up to 15 jobs, so it is proven
there; above, the best heuristic). With one-way setups the heuristics are weak:
2-opt reverses segments and so pays every setup inside them backwards, and the
best heuristic was measured at 1.34x to 2.2x the optimum in 13 of 36 asymmetric
variants. Past 15 jobs, say that the order is a heuristic one.

```sql
SELECT opt_sequence_best_of([0.0, 4.0, 1.0,  2.0, 0.0, 5.0,  3.0, 1.0, 0.0], 3) AS r,
       opt_sequence_exact([0.0, 4.0, 1.0,  2.0, 0.0, 5.0,  3.0, 1.0, 0.0], 3).guarantee AS proven;
```

### Due-date scheduling with setups — `schedule_*`

```text
opt_schedule_<member>(processing_times DOUBLE[], due_dates DOUBLE[], priorities DOUBLE[],
                      setup_matrix DOUBLE[], n_jobs BIGINT)
  -> STRUCT("order" BIGINT[], total_weighted_tardiness DOUBLE, makespan DOUBLE)
```

The setup matrix is **(n+1)×(n+1)**: index 0 is a virtual start, so row 0 is
the setup before the first job (see `anofox-optimize-data-prep`). Members:
`edd` (textbook, ignores setups and priorities), `wspt`, `atcs`,
`local_search`, `exact` (≤ 14 jobs), `best_of`.

```sql
SELECT opt_schedule_best_of([4.0, 6.0], [5.0, 8.0], [1.0, 2.0],
                            [0.0, 1.0, 2.0,  0.0, 0.0, 3.0,  0.0, 1.0, 0.0], 2) AS r;
```

### Shelf assortment — `assortment_*`, `'cannibalize'` or `'recapture'`

```text
opt_assortment_<member>(margins DOUBLE[], base_demands DOUBLE[],
                        substitution_matrix DOUBLE[], max_listed BIGINT,
                        demand_on_delist VARCHAR)   -- 'cannibalize' | 'recapture'
  -> STRUCT(listed BOOLEAN[], captured_margin DOUBLE, demand_on_delist VARCHAR,
            guarantee VARCHAR, bound DOUBLE, gap DOUBLE)
```

`substitution_matrix[j*n+i]` (0-based j, i) in [0,1] is the share of j's demand
that moves to i. Members (both models): `top_margin` (naive),
`greedy_marginal`, `local_search`, `best_of`; all heuristic, with no bound.
`demand_on_delist` is matched ignoring case and surrounding blanks; any other
value, the British spelling included, is an error.

| | `'cannibalize'` | `'recapture'` |
|---|---|---|
| Question | what to stock when products steal from each other | which survivors soak up demand when we drop products |
| A listed product earns | margin × (demand − what other *listed* products take) | margin × demand in full, plus demand from *delisted* products at its own margin |
| Listing a near-duplicate | destroys value | is neutral |
| High-margin, low-demand item | rarely worth a slot | can be worth a slot as a recapture sink |

The same shelf under the two models picks different products. On the
`products` table below, product C (margin 8, demand 20) is listed only under
recapture, as the sink for the demand of the products that are dropped:

```sql
SELECT demand_on_delist AS model, list(item ORDER BY item) FILTER (listed) AS shelf
FROM opt_assortment_by('products', 'sku', 'margin', 'demand', 'substitution', 3,
                       demand_on_delist := 'cannibalize')
GROUP BY ALL
UNION ALL
SELECT demand_on_delist, list(item ORDER BY item) FILTER (listed)
FROM opt_assortment_by('products', 'sku', 'margin', 'demand', 'substitution', 3,
                       demand_on_delist := 'recapture')
GROUP BY ALL;
-- cannibalize [A, D, E]; recapture [A, C, F]
```

```sql
SELECT opt_assortment_best_of([5.0, 3.0, 8.0], [100.0, 120.0, 20.0],
                              [0.0, 0.5, 0.3,  0.4, 0.0, 0.2,  0.1, 0.1, 0.0], 2,
                              'recapture') AS r;
```

### Asset selection with a holding limit — `portfolio_*`

```text
opt_portfolio_<member>(expected_returns DOUBLE[], covariance_matrix DOUBLE[],
                       max_holdings BIGINT, max_position_size DOUBLE)   -- cap in (0, 1]
  -> STRUCT(weights DOUBLE[], expected_return DOUBLE, volatility DOUBLE, sharpe DOUBLE)
```

Maximizes Sharpe with weights summing to 1 and none above the cap. Members:
`top_return` (top-k returns, equal weights, ignores covariance — naive),
`top_return_optimized` (same assets, optimized weights), `greedy_sharpe`,
`best_of`.

```sql
SELECT opt_portfolio_best_of([0.10, 0.08, 0.12], [0.04, 0.006, 0.01,  0.006, 0.03, 0.004,  0.01, 0.004, 0.06], 2, 0.7) AS r;
```

### One option per unit under shared budgets — `mckp_*`

```text
opt_mckp_<member>(unit BIGINT[], value DOUBLE[], cost DOUBLE[][], budget DOUBLE[])
  -> STRUCT(chosen BOOLEAN[], total_value DOUBLE, total_cost DOUBLE[], shadow_price DOUBLE[],
            status VARCHAR, violated VARCHAR, guarantee VARCHAR, bound DOUBLE, gap DOUBLE)
```

The recipe: one entry per **option**; `unit[i]` says which unit it belongs to,
`cost[i]` has one entry per budget (`>= 0`). Every unit takes **exactly one**
option and value is maximized with each budget's chosen costs, summed in option
order, within the budget. If a unit may also do nothing, add a `none` option
with value 0 and cost 0, or the cheapest option is forced. Members:
`opt_mckp_greedy_incremental` (deliberately weak: the classical LP greedy,
stops at the first upgrade that does not fit), `opt_mckp_lp_rounding`
(heuristic: its repair can drop the wrong unit, so it misses the optimum even
on three units of two options),
`opt_mckp_exact` (DP for one budget with whole-number costs, otherwise a MIP
refused above 20000 options; at the time limit the answer is 'feasible' and
can differ between machines), `opt_mckp_best_of`. `shadow_price` is the LP relaxation's dual per budget, not the
integer plan's marginal value. No plan fits: `status = 'infeasible'`, no plan,
`violated = 'budget[k]'`.

```sql
SELECT opt_mckp_best_of([1, 1, 1, 2, 2], [0.0, 5.0, 8.0, 0.0, 4.0],
                        [[0.0, 0.0], [3.0, 1.0], [5.0, 2.0], [0.0, 0.0], [2.0, 1.0]], [6.0, 2.0]) AS r;
-- unit 1 takes its middle option, unit 2 its second: value 9, costs [5, 2]
```

### How much to make, and when, against capacity — `lotsize_*`

```text
opt_lotsize_<member>(demand DOUBLE[][][],   -- [scenario][item][period]; one scenario for a plain plan
                     items STRUCT(holding_cost, setup_cost, setup_time, min_lot, max_lot,
                                  lot_multiple, initial_inventory, backlog_cost)[],
                     usage DOUBLE[][],       -- [item][resource], capacity per unit
                     capacity DOUBLE[][],    -- [resource][period]; NULL is an error, never 0
                     bom DOUBLE[][])         -- [parent][child] quantity_per, or [] / NULL
  -> STRUCT(production, setup, dependent_demand, inventory, backlog, utilization, capacity_dual,
            setup_cost, holding_cost, backlog_cost, total_cost, scenario_cost, status, violated,
            guarantee, bound, gap)
```

Capacitated lot sizing (MRP / S&OP supply): minimizes setup plus holding (plus
backlog) cost. The inventory balance is generated by the family, never written
by the caller. Lead time 0; a setup takes `setup_time` on every resource the
item uses; a lot is a multiple of `lot_multiple`, at least `min_lot`, at most
`max_lot`. Without `backlog_cost` demand is met on time or the result is
`status = 'infeasible'` with `violated = 'capacity[...]'` and no plan; with it,
demand may be late but is cleared by the last period. Members:
`opt_lotsize_lot_for_lot` (deliberately weak: a setup almost every period),
`opt_lotsize_silver_meal_capacitated` (heuristic, plans items one at a time,
can fail where a plan exists: `status = 'not_found'`), `opt_lotsize_exact`
(MIP, refused above 5000 variables), `opt_lotsize_best_of`. On the bakery fixture: 1050, 761, 693, 693.
A BOM makes a parent's production draw `quantity_per` of each child in the same
period (`dependent_demand`), inside the model; a cyclic BOM raises. On the
bicycle (frame + 2 wheels) of `test/sql/usecase_lotsize.test`: 840, 500, 480, 480.
More than one demand scenario makes it a two-stage sample average approximation:
production and setups shared, inventory and backlog per scenario, the mean cost
minimized. `exact` is then optimal for the sample of scenarios given, not for
the distribution; planning for the mean demand cost 390 in expectation on the
SAA fixture against the SAA plan's 376.

```sql
SELECT r.total_cost, r.status, r.guarantee
FROM (SELECT opt_lotsize_exact([[[30.0, 20.0, 40.0]]],
        [{'holding_cost': 0.5, 'setup_cost': 60.0, 'setup_time': 20.0, 'min_lot': NULL, 'max_lot': NULL,
          'lot_multiple': 10.0, 'initial_inventory': 0.0, 'backlog_cost': NULL}],
        [[1.0]], [[140.0, 140.0, 60.0]], []) AS r);
```

### Scarce supply to customers over lanes — `transport_*`

```text
opt_transport_<member>(supply DOUBLE[], demand DOUBLE[], priority DOUBLE[],
                       lane_source BIGINT[], lane_sink BIGINT[], lane_cost DOUBLE[],   -- 1-based
                       objective VARCHAR, single_source BOOLEAN)
  -> STRUCT(flow DOUBLE[], unmet DOUBLE[], shadow_price DOUBLE[], total_cost DOUBLE,
            fill_rate DOUBLE[], min_fill DOUBLE, status VARCHAR, violated VARCHAR,
            guarantee VARCHAR, bound DOUBLE, gap DOUBLE)
```

Force majeure, plant-to-customer, warehouse-to-store. Lanes have no capacity;
a pair without a lane cannot ship; unmet demand is allowed, so `violated` is
always NULL. The **objective is the question to ask the user**, because the
three answer different questions: `'min_cost'` (ship the most, then the
cheapest), `'max_priority_fill'` (most priority × units, `priority` = value of
a unit at that sink), `'fair_share'` (raise the lowest fill rate); each then
ships the most, then at least cost. Members: `opt_transport_proportional`
(pro-rata, deliberately weak, cost-blind), `opt_transport_priority_fill` (weak
greedy by priority), `opt_transport_lp` (exact, fractional; refuses
`single_source`), `opt_transport_mip` (exact, whole units, needed for
`single_source`), `opt_transport_best_of`. `shadow_price[i]` = Δ`total_cost` for
one more unit at source `i` (LP duals; a slope, not a quote for big changes).

```sql
SELECT r.total_cost, r.shadow_price, r.guarantee
FROM (SELECT opt_transport_best_of([60.0, 40.0], [50.0, 30.0, 40.0], [1.0, 2.0, 1.0],
                                   [1, 1, 2, 2], [1, 2, 2, 3], [4.0, 6.0, 5.0, 3.0],
                                   'min_cost', false) AS r);
```

### Several capacities at once — `knapsack_md_*` and `pack_vector_*`

When an item uses more than one resource — kg **and** m³ on a truck, CPU
**and** RAM on a host — the one-dimensional `knapsack_*` / `pack_*` see only
one of them. Every dimension here is a hard, independent capacity.

```text
opt_knapsack_md_<member>(values DOUBLE[], weights DOUBLE[][] /*[item][dim]*/, capacity DOUBLE[] /*[dim]*/)
  -> STRUCT(selected BOOLEAN[], total_value DOUBLE, total_weight DOUBLE[], guarantee, bound, gap)
opt_pack_vector_<member>(sizes DOUBLE[][] /*[item][dim]*/, capacity DOUBLE[] /*[dim]*/)
  -> STRUCT(bins_used BIGINT, assignment BIGINT[], loads DOUBLE[][], guarantee, bound, gap)
```

Knapsack members: `opt_knapsack_md_greedy_dominant` (weak: value per largest
normalized weight, blind to complementary items), `opt_knapsack_md_greedy_surrogate`
(value per LP-dual-weighted weight; still heuristic), `opt_knapsack_md_exact` (MIP,
refuses above 100 items), `opt_knapsack_md_best_of`. Packing members:
`opt_pack_vector_next_fit` (weak), `opt_pack_vector_first_fit_decreasing` (by largest
normalized size), `opt_pack_vector_exact` (MIP, refuses above 40 items),
`opt_pack_vector_best_of`. Bins are identical; different host types are not modelled.

```sql
SELECT opt_knapsack_md_best_of([6.0, 6.0, 10.0], [[5.0, 1.0], [1.0, 5.0], [4.0, 4.0]], [6.0, 6.0]).total_value AS best,
       opt_pack_vector_best_of([[6.0, 1.0], [1.0, 6.0], [5.0, 5.0]], [7.0, 7.0]).bins_used AS bins;
-- best 12, bins 2
```

## Choosing the member

| You need | Use |
|---|---|
| The best heuristic answer | `*_best_of` (scheduling with ≤ 14 jobs: also `schedule_exact`) |
| A proven optimum on a small instance | `schedule_exact` (≤ 14 jobs); `knapsack_best_of` where its DP runs |
| An honest baseline to show what optimizing buys | `pack_next_fit`, `knapsack_greedy_value`, `wave_as_given`, `sequence_as_given`, `schedule_edd`, `assortment_top_margin` (with the same `demand_on_delist` as the solve), `portfolio_top_return` |
| To reproduce today's policy | `sequence_as_given`, `wave_as_given` on lists in **today's** order. In a `*_by` long form, `as_given` means item-id order, which is today's order only if the ids sort that way (see `anofox-optimize-evaluate`) |
| Speed on a very large input | a single greedy member (`pack_first_fit_decreasing`, `knapsack_greedy_ratio`) |
| To separate "wrong assets" from "wrong weights" | `portfolio_top_return` vs `portfolio_top_return_optimized` |

## Questions to ask before solving

- Must every item be placed (pack, wave), or may some be left out (knapsack)?
- Is there one capacity per bin/wave, the same for all? (Yes is the only case supported.)
- Do due dates matter (schedule), or only changeover cost (sequence)?
- When a product is delisted, does its demand vanish or move (`demand_on_delist`: `'cannibalize'` or `'recapture'`)?
- How large is the instance? `schedule_exact` refuses above 14 jobs; the
  assortment and portfolio families are comfortable in the hundreds, not millions.

See also: `anofox-optimize-data-prep` (turn tables into these arrays and
matrices), `anofox-optimize-solve` (run a family over a table, per group),
`anofox-optimize-evaluate` (is the answer feasible, and how good is it),
`anofox-optimize-visualize` (plot the decision).

Reference docs: `docs/guides/02-choosing-a-family.md`, `docs/theory/02-packing-and-knapsack.md`,
`docs/theory/03-sequencing-and-scheduling.md`, `docs/theory/04-selection.md`, `docs/API_REFERENCE.md`.
