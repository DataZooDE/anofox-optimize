# Validating Results

> An optimizer's output looks equally plausible whether it is optimal or
> badly wrong. Here is how to tell.

**Use this guide to:**
- Check a result is feasible before you act on it
- Bound how far a heuristic is from optimal
- Build a regression test that would actually fail

This guide exists because of a real defect in this library: the scheduling
local search returned **168** on an instance whose proven optimum was **60**,
and nothing about the answer looked wrong. It was caught only by comparing
against a value computed independently.

## 1. Feasibility first

Every family has constraints that a buggy solver could violate. Check them
directly — they are cheap.

```sql
-- packing: every item in exactly one valid bin, no empty bin, no bin over
-- capacity. A bin fits when its sizes, summed in item order, are within
-- capacity: list_sum in item order, not sum(), whose order is undefined.
-- Checking only the length is not enough: [1, 0] has the right length,
-- and bin 0 is never summed.
WITH r AS (
  SELECT opt_pack_best_of(list(size ORDER BY pos), 1000.0) AS p,
         list(size ORDER BY pos) AS sizes
  FROM ordered_items
)
SELECT
  len(p.assignment) = len(sizes)                                    AS one_bin_per_item,
  list_bool_and(list_transform(p.assignment,
      lambda a: a IS NOT NULL AND a BETWEEN 1 AND p.bins_used))      AS bin_ids_valid,
  len(list_distinct(p.assignment)) = p.bins_used                   AS no_empty_bin,
  list_bool_and(list_transform(range(1, p.bins_used + 1),
      lambda b: list_sum(list_filter(sizes, lambda s, i: p.assignment[i] = b)) <= 1000.0))
                                                                    AS within_capacity
FROM r;
```

```sql
-- portfolio: one finite, non-negative weight per asset, at most k holdings,
-- no position over the cap, weights sum to 1
WITH r AS (SELECT opt_portfolio_best_of(mu, cov, 5, 0.35) AS p, mu FROM inputs)
SELECT
  len(p.weights) = len(mu)                                          AS one_weight_per_asset,
  list_bool_and(list_transform(p.weights,
      lambda w: w IS NOT NULL AND isfinite(w) AND w >= -1e-12))     AS weights_valid,
  len(list_filter(p.weights, lambda w: w > 1e-9)) <= 5              AS cardinality_ok,
  list_max(p.weights) <= 0.35 + 1e-9                                AS cap_ok,
  abs(list_sum(p.weights) - 1.0) < 1e-6                             AS weights_sum_to_one
FROM r;
```

```sql
-- scheduling / sequencing: the order is a genuine permutation
WITH r AS (SELECT opt_schedule_best_of(p, d, w, s, n)."order" AS ord FROM inputs)
SELECT len(ord) = (SELECT count(*) FROM jobs)
   AND len(list_distinct(ord)) = len(ord) AS is_a_permutation
FROM r;
```

## 2. Bound the gap with something independent

A heuristic tells you what it found, never how good it is. Get a second
opinion that does not come from the same code path.

### Use the exact solver on a small case

```sql
-- how far is the heuristic on an instance small enough to solve exactly?
SELECT
  opt_schedule_local_search(p, d, w, s, n).total_weighted_tardiness AS heuristic,
  opt_schedule_exact(p, d, w, s, n).total_weighted_tardiness        AS optimal
FROM inputs;
```

`schedule_best_of` does not use `schedule_exact`'s order and can lose to it, so on
a small instance run both. With at most 10 jobs every scheduling member's `bound`
is the optimum itself (it runs the exact dynamic program only to certify),
unless the program's label budget (2^18) runs out, so its `gap` already says how
far it is; above 10 jobs the bound is a weak relaxation.
(`sequence_best_of` does run `sequence_exact` up to 15 jobs; above, `sequence_exact`
answers `'refused'`.) `schedule_exact` answers `'refused'` beyond 14 jobs and `knapsack_best_of`'s DP is
pseudo-polynomial (past its limits it falls back to greedy and labels the
answer `'heuristic'`), so this
works on a scaled-down version of your problem.
A heuristic that is near-optimal on small instances is not guaranteed to be
near-optimal on large ones — but one that is *far off* on small instances
will not improve with size.

The planning families return long forms, so their checks are aggregates over
the plan. Sum in a fixed order with `list_sum`, as the families do.

```sql
-- supply allocation: no plant ships more than it has, and every customer's
-- inflow plus its unmet quantity is exactly its order
WITH f AS (
  SELECT model_id, source, sink, flow, supply, demand, unmet
  FROM opt_transport_by('brake_plants', 'brake_customers', 'brake_freight',
                        algorithms := ['proportional', 'priority_fill', 'lp'])
),
per_source AS (
  SELECT model_id, list_sum(list(flow ORDER BY sink)) <= max(supply) AS ok FROM f GROUP BY model_id, source
),
per_sink AS (
  SELECT model_id, abs(list_sum(list(flow ORDER BY source)) + max(unmet) - max(demand)) < 1e-9 AS ok
  FROM f GROUP BY model_id, sink
)
SELECT (SELECT bool_and(ok) FROM per_source) AS no_plant_over_supply,
       (SELECT bool_and(ok) FROM per_sink)   AS every_order_accounted_for;
```

```sql
-- lot sizing: inventory balance per item and period
-- (start + production - demand = end, with no backlog allowed here)
WITH p AS (
  SELECT model_id, item, period, demand, production, inventory, backlog,
         lag(inventory, 1, 0) OVER (PARTITION BY model_id, item ORDER BY period) AS start
  FROM opt_lotsize_by('lot_demand', 'lot_items', 'lot_usage', 'lot_capacity',
                      algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'best_of'])
)
SELECT bool_and(abs(start + production - demand - inventory) < 1e-9) AS inventory_balances,
       bool_and(backlog = 0)                                          AS nothing_backlogged
FROM p;
```

The oven-capacity check is in [Working With Your Tables](03-working-with-your-tables.md#families-that-read-several-tables);
the one-option-per-unit and per-budget checks are in the
[multiple-choice knapsack guide](families/mckp.md#checking-a-plan), and the
per-dimension checks in the [multi-dimensional guide](families/multidim.md).
Each family's runnable example in [`examples/`](../../examples/) runs all of
them and fails if one turns false.

### Read the certificate the result carries

Every result ends with `guarantee`, `bound` and `gap` (long forms carry them
before `row_order`; `bound` bounds the family's primary objective, which each
description names, and `gap = |objective - bound| / max(|objective|, 1)`; the `_objectives_by` summaries add the metrics `bound`,
`gap` and `proven_optimal`):

| `guarantee` | meaning | `bound`, `gap` |
|---|---|---|
| `'exact'` | proven optimal — also a heuristic answer that meets a proven bound. With `status = 'infeasible'`: infeasibility is proven, and no plan comes back | the objective itself and gap 0; NULL for an infeasible result |
| `'feasible'` | a valid solver plan without an optimality proof: the solver stopped at its time limit or `anofox_optimize_mip_gap`, the plan was repaired after the solver (`mckp_exact`), or the plan does not meet the solver's own bound (`lotsize_exact` at extreme demand ratios); a time-limit answer can differ between machines | the solver's best bound and the remaining gap, when it has one (`transport_*` has none) |
| `'heuristic'` | a valid plan from a member that proves nothing about optimality. With `status = 'infeasible'` (`'not_found'` for `lotsize_*`): only this heuristic found no plan; one may exist, so try `best_of` | a bound when the family has one (L1 bins, Dantzig, LP), else NULL |
| `'refused'` | outside the member's documented limits: too large, or a feature it does not support (`transport_lp` with `single_source`); for the LP/MIP members also a solve that stopped (time limit, numerical failure) before it had any plan. Every other field is NULL, and `status` carries the reason where the result has one | NULL |

`'exact'` is a proof; `'heuristic'` with a bound says how far the answer can at
most be from the optimum. Check the bound below against it: the extension's L1
bound and your own must agree.

```sql
SELECT warehouse_id, r.bins_used, r.guarantee, r.bound, round(r.gap, 3) AS gap
FROM (SELECT warehouse_id, opt_pack_best_of(list(size ORDER BY item_id), 1000.0) AS r
      FROM items GROUP BY warehouse_id)
ORDER BY warehouse_id;
```

### Use a bound you can compute in SQL

Some bounds need no solver at all, and they are the most trustworthy check
you have because they share nothing with the implementation.

```sql
-- packing: you can never use fewer bins than total volume / capacity, per
-- instance (here per warehouse). The tolerance keeps a double total such as
-- 1.2000000000000002 from raising the bound above a feasible packing.
SELECT warehouse_id, ceil(sum(size) / 1000.0 - 1e-9) AS lower_bound
FROM items GROUP BY warehouse_id ORDER BY warehouse_id;

-- knapsack: you can never capture more value than everything, nor exceed capacity
SELECT sum(value) AS upper_bound, 1000.0 AS capacity FROM candidates;
```

If a result violates one of these, the result is wrong. This is worth
asserting in production, not just in tests.

### Compare against the weak member

Every family ships a deliberately naive algorithm. If `best_of` does not beat
it on your data, either your instance is easy (fine — stop optimizing) or
something is broken (not fine).

```sql
SELECT opt_pack_best_of(sizes, cap).bins_used        AS best,
       opt_pack_next_fit(sizes, cap).bins_used       AS naive
FROM inputs;
```

## 3. Write tests that could fail

A test asserting a function returns what it currently returns passes on a
broken implementation. Two rules make tests real:

**Assert against externally computed values.** Construct an instance whose
answer you know independently — by construction, by brute force, or from a
textbook — and assert *that* number.

```sql
-- 60 comes from an independent Held-Karp computation, not from this library
SELECT opt_schedule_exact(p, d, w, s, n).total_weighted_tardiness = 60 FROM fixture;
```

**Assert the naive rule is beaten.** If your fixture is so easy that the
greedy member ties the exact solver, the test proves nothing about the
algorithm — it only proves the instance is trivial.

```sql
SELECT opt_knapsack_greedy_ratio(v, w, cap).total_value
     < opt_knapsack_best_of(v, w, cap).total_value AS fixture_discriminates
FROM fixture;
```

`test/sql/pilot_scenarios.test` in this repository is written to that
standard: every expected value comes from outside the extension — Falkenauer
triplets whose optimum is fixed by construction, subset-sum solved by DP,
Held-Karp scheduling, and portfolio enumeration over all 15,504 subsets.

## 4. When results disagree with a bound

If a solver returns something that beats a bound you computed independently,
suspect the solver — but check the bound too. Both have been wrong here:

- An "exact" scheduler returned 91 against a heuristic's 60. The scheduler
  was wrong (it kept one label per state when the clock depends on the path).
- A portfolio search returned 5.3289 against a "best known" 5.2958. The
  *reference* was wrong — only the top 150 of 15,504 subsets had been
  refined.

The rule that resolves it: a bound proven by construction or exhaustive
enumeration outranks anything produced by a heuristic. A reference produced
by *another* heuristic outranks nothing.
