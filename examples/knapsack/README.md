# Knapsack Examples

> **Most value within a capacity: one van payload (`opt_knapsack_*`) or a truck limited by kg AND m³ (`opt_knapsack_md_*`).**

This folder contains a runnable, self-checking SQL example for the knapsack families of the
anofox-optimize extension. A selection fits when its weights, summed **in item order** with `list_sum`
in doubles, are within the capacity in every dimension, with no tolerance.

## Functions

One dimension, signature `(values DOUBLE[], weights DOUBLE[], capacity DOUBLE)`:

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_knapsack_greedy_value` | Highest value first, ignoring weight | The deliberately weak member; loses whenever value and weight are correlated |
| `opt_knapsack_greedy_ratio` | Highest value per weight first | Optimal for the fractional problem; can be arbitrarily bad for 0/1 |
| `opt_knapsack_best_of` | Both greedy members plus, within its limits, a DP over integer-scaled weights | Proven `exact` when the DP runs on exact units; otherwise `heuristic` (see limits) |
| `opt_knapsack_exact` | Alias of `opt_knapsack_best_of` | Same function, kept for the name |
| `opt_knapsack_by` | Table macro: one row per item (`selection` schema) | Default algorithm `best_of`, which pays the DP per group |
| `opt_knapsack_objectives_by` | Table macro: `total_value`, `total_weight`, `items_selected`, `bound`, `gap`, `proven_optimal` | Comparing members |

**Limits of `best_of`:** the DP runs only when its table, items × (capacity + 1) cells in the coarsest unit
among 1, 0.1, …, 0.000001 that makes every weight whole (0.0001, rounding weights up, when there is none or
that table would pass a limit), is at most 50 million cells and fits within
`anofox_optimize_knapsack_max_memory` (default `'512MB'`, `'64MB'` in DuckDB-Wasm). Past either limit, or
with weights rounded to 0.0001 (1/3, nine decimals), or when the DP's answer summed over capacity in doubles
(0.1 + 0.2 + 0.3 > 0.6) and was repaired, it returns `heuristic` without raising. Tonnes to the gram (six
decimals) are proven while the table stays within the limits. Time and memory grow with items × capacity.

Several dimensions, signature `(values DOUBLE[], weights DOUBLE[][], capacity DOUBLE[])`:

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_knapsack_md_greedy_dominant` | Value per largest normalized weight | The deliberately weak member: blind to complementary items |
| `opt_knapsack_md_greedy_surrogate` | Value per dual-price-weighted weight from the LP | Often better where dimensions trade off; still heuristic, can lose to greedy_dominant |
| `opt_knapsack_md_exact` | MIP (HiGHS) | **Refused above 100 items**; at the time limit or a positive `anofox_optimize_mip_gap` returns `feasible` |
| `opt_knapsack_md_best_of` | Both greedy members and, within 100 items, exact | Never loses to a member; above 100 items heuristic |
| `opt_knapsack_md_by` | Table macro: one row per item and dimension; capacities in a `(dim, capacity)` table | Default algorithm `best_of` |
| `opt_knapsack_md_objectives_by` | Table macro: the summary per algorithm | Comparing members |

## The certificate

Every result ends with `guarantee, bound, gap`; `bound` is an **upper** bound on `total_value`.
In one dimension it is the Dantzig bound (the LP relaxation: items by value per weight, the critical item
taken fractionally) and `gap = (bound - total_value) / max(|total_value|, 1)`, an upper estimate.
`exact` means `bound = total_value` and gap 0. For `knapsack_md_*` the bound is the LP relaxation's value
(the smallest single-dimension fractional bound when the LP is not solved).

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_knapsack_examples.sql`](synthetic_knapsack_examples.sql) | Two depot vans (16 and 5 shipments, payload 20, optimum by enumerating every subset), the Dantzig bound recomputed in SQL, a 3.5 t parcel van weighed in tonnes to the gram (optimum 386 proven by enumerating 2^12 loads, best_of `exact`; thirds and 0.1 + 0.2 + 0.3 > 0.6 stay `heuristic`), and a truck over 1000 kg and 20 m³ (14 consignments, optimum 1677 by enumerating 2^14 loads); 36 checks | Synthetic, deterministic |

The spread: north van `greedy_value` 42, `greedy_ratio` 54, `best_of` 56 (optimum); south van 27, 31, 36
(optimum). Truck: `greedy_dominant` 1102 (34% below), `greedy_surrogate` 1534, `exact` and `best_of`
1677 (optimum).

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/knapsack/synthetic_knapsack_examples.sql
```

A query whose result row is made only of booleans is a check; the example is broken if any is false.

---

## Usage

### Scalar members and the certificate

```sql
SELECT opt_knapsack_greedy_value(list(value ORDER BY shipment_id), list(weight ORDER BY shipment_id), 1000.0).total_value AS by_value,
       opt_knapsack_greedy_ratio(list(value ORDER BY shipment_id), list(weight ORDER BY shipment_id), 1000.0).total_value AS by_ratio,
       opt_knapsack_best_of(list(value ORDER BY shipment_id), list(weight ORDER BY shipment_id), 1000.0) AS best_of
FROM shipments;
```

### Long form and a feasibility check

```sql
SELECT model_id, metric, value
FROM opt_knapsack_objectives_by('shipments', 'shipment_id', 'value', 'weight', 1000.0,
                                algorithms := ['greedy_value', 'greedy_ratio', 'best_of'])
WHERE metric IN ('total_value', 'bound', 'proven_optimal')
ORDER BY model_id, metric;

-- A check: every member's selected weights, in item order, within capacity.
SELECT bool_and(load <= 1000.0) AS every_load_within_capacity
FROM (SELECT model_id, coalesce(list_sum(list(weight ORDER BY item) FILTER (WHERE selected)), 0) AS load
      FROM opt_knapsack_by('shipments', 'shipment_id', 'value', 'weight', 1000.0,
                           algorithms := ['greedy_value', 'greedy_ratio', 'best_of'])
      GROUP BY model_id);
```

### Several dimensions: a truck over kg and m³

```sql
SELECT model_id, metric, value
FROM opt_knapsack_md_objectives_by('consignment_dims', 'item', 'dim', 'value', 'amount', 'truck',
                                   algorithms := ['greedy_dominant', 'greedy_surrogate', 'best_of'])
WHERE metric IN ('total_value', 'bound', 'proven_optimal')
ORDER BY model_id, metric;
```
