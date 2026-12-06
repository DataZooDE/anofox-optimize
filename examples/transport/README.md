# Allocation (Transport) Examples

> **Split a scarce supply across customers over lanes** — at least freight, by priority, fairly, or one plant per customer — and see what one more unit at each source is worth.

This folder contains a runnable, self-checking SQL walkthrough of the `opt_transport_*` family on
a force-majeure case: three plants can make 588 brake sets against 735 ordered by six customers
(80%). Unmet demand is allowed — under a shortage that is the point — so every instance is
feasible and `violated` is always NULL. Every optimum it relies on is proven in plain SQL, without
calling the extension.

## Functions

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_transport_proportional` | Pro-rata: each plant splits its supply over its lanes in proportion to demand | **Deliberately weak.** Blind to cost, priority and objective: fair (everyone at 80%) but pays every long haul — 9807.09 against the optimum 4222 (2.3×) |
| `opt_transport_priority_fill` | Customers in descending priority each take what they can, cheapest lane first | **Deliberately weak** greedy. Starves the lowest priority (one customer at 0% fill), dearer than optimal (5670). It does reach the `max_priority_fill` optimum on this complete lane set |
| `opt_transport_lp` | One HiGHS LP per stage of the objective, each stage holding the earlier at their optimum | Fractional quantities. **Refuses `single_source`**; refused above 100000 lanes |
| `opt_transport_mip` | The same stages as a MIP: whole units, one binary per lane with `single_source` | Whole units are a real restriction (fair share 0.797, not 0.8, here); refused above 20000 columns |
| `opt_transport_best_of` | Best of `lp` (`mip` with `single_source`) and both baselines under the objective's ranking | The default; in practice the solver member |
| `opt_transport_by` | Table macro, the `flow` schema: one row per lane per algorithm | `supply_data(source, qty)`, `demand_data(sink, qty, priority)`, `lanes_data(source, sink, unit_cost)` |
| `opt_transport_objectives_by` | Table macro, one row per (algorithm, metric) | `bound`, `delivered`, `gap`, `min_fill`, `priority_value`, `proven_optimal`, `total_cost`, `unmet` |

**Objectives** (`objective :=`, each lexicographic, and each ends with *ship as much as the lanes
allow, then at least cost*): `'min_cost'` (most delivered, then cheapest), `'max_priority_fill'`
(most Σ priority × received first), `'fair_share'` (highest lowest fill rate first; with every lane
present that is supply / demand). `single_source := true` serves each customer from at most one
plant.

**Feasibility.** What a source ships, summed in lane order with `list_sum`, is within its supply;
what a sink receives plus `unmet` equals its demand.

**Certificate.** Every result ends with `guarantee, bound, gap`. A solver member reports `'exact'`
with `gap = 0` when every stage was proven optimal; `bound` is on the objective's own measure
(`total_cost` for `min_cost`, priority-weighted units for `max_priority_fill`, `min_fill` for
`fair_share`). The baselines report `'heuristic'` with the **bound of the objective's LP** — under
`min_cost` the certified optimum 4222, so pro-rata's gap is (9807.09 − 4222) / 9807.09 — and
`'exact'` only when they match the LP on every stage. The bound is on the headline only: under
`fair_share` pro-rata meets it (gap 0) while paying more freight than `lp`. A stage stopped by
`anofox_optimize_time_limit` gives `'feasible'` with no bound. A refused call has
`guarantee = 'refused'`, `status = 'refused: <reason>'` and no plan.

**Shadow price.** `shadow_price[i]` (solver members only) is the change in `total_cost` for one
more unit of supply at source `i`, re-optimised under the same objective: `[14, 5, 19]` here — one
more set at Lyon adds 5 to the bill. It is a slope (valid for small changes); for `mip` it is the
LP's over the lanes the MIP chose and ignores whole-unit rounding. The example checks it against
the MODI potentials and against a re-solve with +1 supply.

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_transport_examples.sql`](synthetic_transport_examples.sql) | Brake sets at 80% supply: every member under `min_cost` (MODI-certified 4222), shadow prices, `fair_share` (0.8; whole-unit 0.797 proven), `max_priority_fill` (1860 by exchange argument), `single_source` (729 assignments enumerated, 5722; `lp` refused), `_by` and `_objectives_by`; 52 checks | Synthetic, deterministic |

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/transport/synthetic_transport_examples.sql
```

A row made only of booleans is a check; every column must read `true`.

---

## Usage

### Freight and fill rate per member

```sql
-- 588 brake sets against 735 ordered; min_cost optimum 4222, pro-rata 9807.09.
SELECT model_id, sum(flow) AS shipped, round(sum(cost), 2) AS freight, round(min(fill_rate), 3) AS worst_fill
FROM opt_transport_by('brake_plants', 'brake_customers', 'brake_freight',
                      algorithms := ['proportional', 'priority_fill', 'lp', 'mip', 'best_of'])
GROUP BY model_id ORDER BY freight;
```

### Check a plan: supply per plant, demand per customer

```sql
WITH f AS (SELECT * FROM opt_transport_by('brake_plants', 'brake_customers', 'brake_freight',
                                          algorithms := ['proportional', 'best_of']))
SELECT
  (SELECT bool_and(shipped <= supply) FROM (
     SELECT model_id, source, list_sum(list(flow ORDER BY sink)) AS shipped, any_value(supply) AS supply
     FROM f GROUP BY ALL)) AS within_supply,
  (SELECT bool_and(abs(received + unmet - demand) < 1e-9) FROM (
     SELECT model_id, sink, list_sum(list(flow ORDER BY source)) AS received,
            any_value(unmet) AS unmet, any_value(demand) AS demand
     FROM f GROUP BY ALL)) AS received_plus_unmet_is_demand;
```

### Fair share, and customers who refuse split deliveries

```sql
SELECT 'fair_share' AS objective, model_id, metric, round(value, 4) AS value
FROM opt_transport_objectives_by('brake_plants', 'brake_customers', 'brake_freight',
                                 objective := 'fair_share', algorithms := ['proportional', 'lp', 'mip'])
WHERE metric IN ('total_cost', 'min_fill')
UNION ALL
SELECT 'single_source', model_id, metric, value
FROM opt_transport_objectives_by('brake_plants', 'brake_customers', 'brake_freight',
                                 single_source := true, algorithms := ['lp', 'mip'])
WHERE metric IN ('total_cost', 'proven_optimal')
ORDER BY objective, model_id, metric;
```
