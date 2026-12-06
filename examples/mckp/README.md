# Multiple-Choice Knapsack Examples

> **One option per unit, under one or more shared budgets** — a spend level per region, a lever per warehouse.

This folder contains a runnable, self-checking SQL walkthrough of the `opt_mckp_*` family: a
marketing-mix budget allocation (15 regions × 4 spend levels, one budget) and a two-budget case
(cash and headcount). Every optimum it relies on is proven in plain SQL, without calling the
extension.

## Functions

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_mckp_greedy_incremental` | The classical LP greedy: start at each unit's cheapest option, take upper-hull upgrades by value per (aggregate) cost until the **first** that does not fit | **Deliberately weak.** Leaves budget idle and never picks an option off the hull (the first step of an S-curve). On the marketing mix it reaches 242 of 264 (−8%), on the warehouses 177 of 220 (−20%) |
| `opt_mckp_lp_rounding` | Solves the LP relaxation, keeps each unit's largest LP share, repairs overruns, spends what is left on upgrades that fit | Good heuristic, no proof: it reaches the optimum on both instances here but still says `heuristic`, and misses it on three campaigns of two options (2 where 3 fits: its repair can drop the wrong unit). Refused above 100000 options |
| `opt_mckp_exact` | One budget with whole-number costs: a dynamic program; otherwise a MIP solved by HiGHS | Proven optimum. MIP refused above 20000 options; at the time limit (`anofox_optimize_time_limit`, default 10 s) it returns `feasible` |
| `opt_mckp_best_of` | Runs `exact`; unless that is proven optimal, also both heuristics; returns the best plan that fits | The default. Carries the best claim it has |
| `opt_mckp_by` | Table macro, one row per option in and out (`WHERE selected` is the plan) | Grouped instances from a table; `cost_col` is one column per budget |
| `opt_mckp_objectives_by` | Table macro, one row per (member, metric) | Compare members: `total_value`, `total_cost[k]`, `shadow_price[k]`, `units`, `bound`, `gap`, `proven_optimal` |

Exactly one option per unit is chosen — if a unit may stay as it is, give it a `none` option with
value 0 and cost 0. A plan fits when, for every budget, the chosen costs **summed in option order
in doubles** (`list_sum`) are within the budget, with no tolerance. Infeasible budgets return no
plan: `status = 'infeasible'` and `violated` names the budget to raise (`budget[k]`).

**Certificate.** Every result ends with `guarantee, bound, gap`. This family maximizes, so `bound`
is an **upper** bound: the LP relaxation's for the heuristics, the proven optimum for `exact`.
`'exact'` means `gap = 0` and `total_value = bound`; `gap = |total_value − bound| / max(|total_value|, 1)`.

**Shadow price.** `shadow_price[k]` is the **LP relaxation's** dual of budget `k`, the same for
every member: how much the relaxation's value rises per extra unit of that budget. It is not the
integer plan's margin — on the marketing mix the dual is 2 per kEUR, yet the integer optimum does
not move from 100 to 101 kEUR. Re-solve with the bigger budget before acting on it.

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_mckp_examples.sql`](synthetic_mckp_examples.sql) | Marketing mix (DP-proven optimum 264) and cash + headcount (729 plans enumerated, optimum 220); every member, `_by`, `_objectives_by`, the certificate and the shadow price, where lp_rounding falls short (8 plans enumerated), 42 checks | Synthetic, deterministic |

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/mckp/synthetic_mckp_examples.sql
```

A row made only of booleans is a check; every column must read `true`.

---

## Usage

### Spread on the marketing mix

```sql
-- 15 regions x 4 spend levels (S-shaped lift), one budget of 100 kEUR; the optimum is 264.
WITH l AS (SELECT list(region ORDER BY region, level) AS u, list(lift ORDER BY region, level) AS v,
                  list([spend] ORDER BY region, level) AS c FROM spend_levels)
SELECT opt_mckp_greedy_incremental(u, v, c, [100.0]).total_value AS greedy,   -- 242, budget left idle
       opt_mckp_lp_rounding(u, v, c, [100.0]).total_value        AS lp_rounding,
       opt_mckp_exact(u, v, c, [100.0]).total_value              AS optimum,  -- 264
       opt_mckp_exact(u, v, c, [100.0]).shadow_price[1]          AS lp_dual_per_keur
FROM l;
```

### Two budgets from a table, checked

```sql
-- One cost column per budget, in budget order; recheck each budget with the ordered sum.
SELECT model_id, sum(value) FILTER (WHERE selected) AS saving,
       list_sum(list(cost[1] ORDER BY unit, option) FILTER (WHERE selected)) <= 90 AS cash_fits,
       list_sum(list(cost[2] ORDER BY unit, option) FILTER (WHERE selected)) <= 6  AS heads_fit
FROM opt_mckp_by('levers', 'warehouse', 'lever', 'saving', ['cash', 'heads'], budget := [90, 6],
                 algorithms := ['greedy_incremental', 'lp_rounding', 'exact', 'best_of'])
GROUP BY model_id ORDER BY saving;
```

### Compare members and read the certificate

```sql
SELECT model_id, metric, value
FROM opt_mckp_objectives_by('levers', 'warehouse', 'lever', 'saving', ['cash', 'heads'], budget := [90, 6],
                            algorithms := ['greedy_incremental', 'exact'])
WHERE metric IN ('total_value', 'bound', 'gap', 'proven_optimal')
ORDER BY model_id, metric;
```
