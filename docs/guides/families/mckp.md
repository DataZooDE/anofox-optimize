# Multiple-choice knapsack — `mckp_*`

> One option per unit, under one or more shared budgets.

**Use this family when** every unit (a region, a warehouse, a shipment group, a
customer) must take **exactly one** of its own options, each option has a value
and a cost under each budget, and the budgets are shared across units:

- a spend level per region under a marketing budget;
- a lever per warehouse (none, automation, extra staffing) under a cash and a
  headcount budget;
- a service level per shipment group under a freight budget;
- a discount tier per customer under a margin budget.

`knapsack_*` is the wrong tool for these: it chooses items independently, so it
can take two spend levels for one region, or none.

## The model

```text
opt_mckp_<member>(unit BIGINT[], value DOUBLE[], cost DOUBLE[][], budget DOUBLE[])
  -> STRUCT(chosen BOOLEAN[], total_value DOUBLE, total_cost DOUBLE[], shadow_price DOUBLE[],
            status VARCHAR, violated VARCHAR, guarantee VARCHAR, bound DOUBLE, gap DOUBLE)
```

One list entry per **option**. `unit[i]` names the unit option `i` belongs to (a
unit's options need not be adjacent), `value[i]` is its value (finite, may be
negative), `cost[i]` holds one cost per budget (finite, `>= 0`), and `budget`
holds the budgets (finite, `>= 0`). It maximizes the total value; a plan fits
when, for every budget, the chosen costs **summed in option order in doubles**
are within the budget, with no tolerance.

- **Doing nothing is an option you add.** Exactly one option per unit is
  chosen. If a unit may also stay as it is, give it a `none` option with value
  0 and cost 0; without one, the cheapest option is forced.
- **Costs add up, values add up.** There are no interactions between units.
- **Budgets are hard.** There is no penalty for going over; a plan that does
  not fit is never returned.

| Field | Meaning |
|---|---|
| `chosen` | one boolean per option, exactly one `true` per unit |
| `total_value`, `total_cost` | the plan's value, and its cost per budget (the ordered sum) |
| `shadow_price` | per budget, the **LP relaxation's** dual: how much the relaxation's value rises per extra unit of that budget. The same for every member; `>= 0`; NULL when the relaxation was not solved |
| `status` | `optimal`, `feasible` (a solver stopped early), `heuristic`, `infeasible`, `refused` |
| `violated` | with `status = 'infeasible'` and `guarantee = 'exact'`: the budget that cannot be met, as `budget[k]`; NULL when only a heuristic failed (the budget its attempt overran need not be binding) |
| `guarantee`, `bound`, `gap` | the claim: `bound` is an upper bound on the optimum (the LP relaxation's, or the MIP's) |

`shadow_price` is a property of the relaxation, not of your integer plan. The
integer plan's marginal value of one more euro can be 0 (the next option does
not fit yet) or much larger (it just fits). Read it as "where would a little
more budget pay most", and re-solve with the bigger budget before acting on it.
On a degenerate LP the dual is not unique.

### Members

| Member | What it does | Guarantee |
|---|---|---|
| `greedy_incremental` | **Deliberately weak.** The classical LP greedy: each unit starts at its cheapest option by aggregate cost (each cost divided by its budget, summed), walks its upper-hull upgrade path, and all upgrades are taken by value per aggregate cost until the **first** that does not fit. Leaves budget idle and never uses an option off the hull (the first step of an S-shaped response). | heuristic, LP bound |
| `lp_rounding` | Solves the LP relaxation, gives each unit its option with the largest LP share, repairs overruns, then spends the remaining budget on upgrades that fit. | heuristic, LP bound; refused above 100000 options |
| `exact` | One budget with whole-number costs: a dynamic program (up to 20 million units × budget cells). Otherwise a MIP solved by HiGHS, refused above 20000 options. | exact, or `feasible` at the time limit |
| `best_of` | Runs `exact`; unless that is proven optimal, also the two heuristics; returns the most valuable plan that fits. | the best claim it has |

`lp_rounding` is not a renamed greedy: on the 279 feasible brute-forced
instances in `test/sql/mckp.test` it beats `greedy_incremental` on 125 and loses
to it on 16, and misses the optimum on 19 that `exact` finds. Nor is it `exact`
in disguise: three units of two options under one budget are enough to separate
them (A costs 6 for 1, B 6 for 2, C 9 for 2, budget 13: it returns 2 where A + B
gives 3). Rounding takes B and C (15 > 13), and the repair judges a downgrade by
the overrun it removes — 2 either way — rather than the budget it frees, so it
drops B; its upgrade passes never swap C back out.

**Determinism.** HiGHS runs with one thread and a fixed seed, so the same input
gives the same answer, **unless** the MIP hits `anofox_optimize_time_limit`
(default 10 s, 5 s in DuckDB-Wasm) or `anofox_optimize_mip_gap`. Then the
answer is the incumbent at that moment, with `status` and `guarantee`
`'feasible'`, and it can differ between machines. Check `guarantee` before
calling a plan optimal.

**Decimal costs.** The MIP judges a budget within its tolerance, this family by
the ordered sum in doubles, where `0.1 + 0.2 > 0.3`. A MIP plan that passes the
first and fails the second is cut off and the MIP solved again (up to 16 times),
so `exact` stays proven optimal on decimal data; after that it repairs and says
`'feasible'`.

## Example: cash and headcount

Six warehouses, each takes one lever: `none`, `automation` (cash, no people) or
`staffing` (little cash, one head). Budgets: 90 cash and 6 heads.

```sql
CREATE TABLE levers_demo AS
SELECT u AS warehouse, o AS lever,
       [0, 20 + (u * 13) % 17, 2 + (u * 5) % 4][o + 1]::DOUBLE AS cash,
       [0, 0, 1 + (u * 3) % 3][o + 1]::DOUBLE AS heads,
       [0, 30 + (u * 11) % 23, 18 + (u * 7) % 19][o + 1]::DOUBLE AS saving
FROM range(0, 6) a(u), range(0, 3) b(o);

WITH l AS (SELECT list(warehouse ORDER BY warehouse, lever) AS u, list(saving ORDER BY warehouse, lever) AS v,
                  list([cash, heads] ORDER BY warehouse, lever) AS c FROM levers_demo)
SELECT opt_mckp_greedy_incremental(u, v, c, [90.0, 6.0]).total_value AS greedy,
       opt_mckp_exact(u, v, c, [90.0, 6.0]).total_value AS optimum,
       opt_mckp_exact(u, v, c, [90.0, 6.0]).guarantee AS guarantee
FROM l;
-- greedy 177, optimum 220, guarantee exact
```

## From a table: `mckp_by`

```text
opt_mckp_by(data, unit_col, option_col, value_col, cost_col,
            budget := <number | list>, group_col := NULL, algorithms := ['best_of'])
opt_mckp_objectives_by(... the same arguments ...)
```

- `data` has **one row per option**. `cost_col` is one column name for one
  budget, or a **list of column names**, one per budget, in budget order;
  `budget` is a number, or a list with one budget per cost column. It is
  required.
- Options are ordered by unit, then option, and their costs are summed in that
  order. A `(unit, option)` pair may appear once per group.
- The long form has one row per option, the `choice` schema: the group column,
  `model_id`, `unit`, `option`, `value`, `cost` (one entry per budget), `budget`,
  `selected`, `status`, `violated`, `guarantee`, `bound`, `gap`, `row_order`.
  `WHERE selected` is the plan. An infeasible group keeps its rows with
  `selected` NULL, so it is visible rather than missing.
- The summary has the metrics `total_value`, `total_cost[k]`, `shadow_price[k]`,
  `units`, `bound`, `gap` and `proven_optimal`.

```sql
SELECT model_id, sum(value) FILTER (WHERE selected) AS saving,
       list(unit || ': ' || option ORDER BY unit) FILTER (WHERE selected) AS plan
FROM opt_mckp_by('levers', 'warehouse', 'lever', 'saving', ['cash', 'heads'], budget := [90, 6],
                 algorithms := ['greedy_incremental', 'best_of'])
GROUP BY model_id ORDER BY model_id;
```

```sql
SELECT model_id, metric, value
FROM opt_mckp_objectives_by('levers', 'warehouse', 'lever', 'saving', ['cash', 'heads'], budget := [90, 6])
ORDER BY row_order;
```

## Checking a plan

Recompute every budget with the same ordered sum the family uses: the options
in unit, option order, the chosen costs summed with `list_sum`. An unordered
`sum()` has no defined order, and in doubles that can change the answer.

```sql
SELECT model_id,
       list_sum(list(cost[1] ORDER BY unit, option) FILTER (WHERE selected)) <= 90 AS cash_fits,
       list_sum(list(cost[2] ORDER BY unit, option) FILTER (WHERE selected)) <= 6 AS heads_fit,
       count(*) FILTER (WHERE selected) = count(DISTINCT unit) AS one_per_unit
FROM opt_mckp_by('levers', 'warehouse', 'lever', 'saving', ['cash', 'heads'], budget := [90, 6],
                 algorithms := ['greedy_incremental', 'lp_rounding', 'exact', 'best_of'])
GROUP BY model_id;
```

## Infeasible budgets

When no plan fits, no plan comes back: `status = 'infeasible'`, `chosen`,
`total_value` and `total_cost` are NULL, and `violated` names the budget to
raise. `guarantee = 'exact'` means the infeasibility is proven (a budget below
the sum of its cheapest options, or an infeasible LP or MIP); `'heuristic'`
means that member found no plan that fits although one may exist; try
`best_of`.

```sql
SELECT r.status, r.violated, r.chosen IS NULL AS no_plan
FROM (SELECT opt_mckp_best_of([1, 1, 2, 2], [1.0, 2.0, 1.0, 2.0], [[5.0], [9.0], [5.0], [9.0]], [8.0]) AS r);
-- infeasible, budget[1], true: the cheapest plan costs 10
```

## Limits

| Path | Limit | Past it |
|---|---|---|
| `exact`, one budget, whole-number costs | units × (budget + 1) ≤ 20 million, options × (budget + 1) ≤ 200 million, ≤ 65535 options per unit | the MIP |
| `exact`, MIP | 20000 options | `refused`: every field but `status` and `guarantee` NULL; `best_of` still answers from the heuristics |
| LP relaxation (bound, `shadow_price`, `lp_rounding`) | 100000 options | heuristic `bound` and `shadow_price` NULL; `lp_rounding` refused |
