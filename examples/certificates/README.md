# Certificate Examples

> **Every answer is a checkable claim: each result ends with `guarantee, bound, gap`.**

This folder contains a runnable, self-checking SQL example that reads the certificate across families
and checks every claim against an optimum, a bound or an infeasibility proven independently in SQL.

## What the certificate says

| `guarantee` | Meaning | `bound`, `gap` |
|-------------|---------|----------------|
| `exact` | Proven optimal: the objective equals the bound. Also used for a **proven infeasible** result (`status = 'infeasible'`, no plan, `violated` names the constraint group) | `bound` = the objective, `gap = 0`; both NULL for an infeasible result |
| `feasible` | A valid solver plan without an optimality proof: the solver stopped at its time limit or `anofox_optimize_mip_gap`, the plan was repaired after the solver (`mckp_exact`), or the plan does not meet the solver's own bound (`lotsize_exact` at extreme demand ratios); a time-limit answer can differ between machines | the solver's bound and gap, when it has one (`transport_*` has none) |
| `heuristic` | A valid plan, nothing proven | still a valid bound: a **lower** bound for minimizations (packing's L1 bound), an **upper** bound for maximizations (knapsack's Dantzig / LP bound); for some families no bound at all (NULL) |
| `refused` | The input is outside the member's documented limits: too large (e.g. `opt_pack_vector_exact` above 40 items, `opt_knapsack_md_exact` above 100, `opt_schedule_exact` above 14 jobs) or a feature it does not support (`opt_transport_lp` with `single_source`) | every plan field NULL; use `best_of` |

The `_objectives_by` macros report the same claim as rows: `bound`, `gap` and `proven_optimal`
(1.0 when the guarantee is `exact`, else 0.0).

## Settings

| Setting | Default | Effect on the certificate |
|---------|---------|---------------------------|
| `anofox_optimize_time_limit` | `10.0` s (`5` in DuckDB-Wasm) | A solve that hits it returns its incumbent as `feasible` |
| `anofox_optimize_mip_gap` | `0.0` (prove optimality) | A positive gap turns `exact` into `feasible` whenever the gap is not closed |
| `anofox_optimize_knapsack_max_memory` | `'512MB'` (`'64MB'` in Wasm) | Over it, `opt_knapsack_best_of` skips its DP and returns its best greedy answer as `heuristic` with the Dantzig bound |

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_certificates_examples.sql`](synthetic_certificates_examples.sql) | The settings; pallets (minimization, L1 lower bound, optimum 20 by construction); crates (maximization, optimum by enumeration); a 3000-parcel courier knapsack that is `exact` under the default memory budget and `heuristic` under `'1MB'`; `feasible` from a 50% `mip_gap` on a truck with an enumerated optimum; `refused` above the limits; `infeasible` MCKP and lot-sizing results naming `budget[1]` and `capacity[oven,p3]`; 53 checks | Synthetic, deterministic |

Two things the script makes visible. Under the default budget the courier knapsack reaches 10599, which
equals the floor of the Dantzig bound recomputed in SQL (so it is optimal, proven without the extension);
under `'1MB'` the same call returns 10597, `heuristic`. And the same parcels in tonnes instead of kilograms
return 10598, `heuristic`: the DP's answer summed over 15.0 in doubles and was repaired. Units matter.

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/certificates/synthetic_certificates_examples.sql
```

A query whose result row is made only of booleans is a check; the example is broken if any is false.

---

## Usage

### The settings

```sql
SELECT name, value, description FROM duckdb_settings() WHERE name LIKE 'anofox_optimize%' ORDER BY name;
```

### Reading the claim per member

```sql
-- exact => bins_used = bound and gap 0; heuristic => bound is a lower bound on the bins.
SELECT model_id, metric, value
FROM opt_pack_objectives_by('cartons', 'carton_id', 'size', 1000.0,
                            algorithms := ['next_fit', 'first_fit_decreasing', 'best_of'])
WHERE metric IN ('bins_used', 'bound', 'gap', 'proven_optimal')
ORDER BY model_id, metric;
```

### Refused and infeasible

```sql
-- 41 items is over opt_pack_vector_exact's 40-item limit: refused, every plan field NULL.
SELECT r.guarantee, r.bins_used IS NULL AS no_plan, r.bound IS NULL AS no_bound
FROM (SELECT opt_pack_vector_exact([[1.0, 1.0] FOR i IN range(41)], [10.0, 10.0]) AS r);

-- Three regions whose cheapest level costs 5 each, budget 12: proven infeasible, budget[1] named.
SELECT r.status, r.violated, r.guarantee, r.chosen IS NULL AS no_plan
FROM (SELECT opt_mckp_exact([1, 1, 2, 2, 3, 3], [1.0, 2.0, 1.0, 2.0, 1.0, 2.0],
                            [[5.0], [9.0], [5.0], [9.0], [5.0], [9.0]], [12.0]) AS r);
```
