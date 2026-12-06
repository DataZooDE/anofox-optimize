# Packing Examples

> **Fewest bins: cartons onto pallets (`opt_pack_*`) and VMs onto hosts over several resources (`opt_pack_vector_*`).**

This folder contains a runnable, self-checking SQL example for the bin-packing families of the
anofox-optimize extension. Every member returns a feasible packing: one bin per item, bins numbered
`1..bins_used`, and no bin over capacity when its sizes are summed **in item order** with `list_sum` in
doubles, with no tolerance (in doubles `0.1 + 0.2 + 0.3` is `0.6000000000000001`, over a capacity of 0.6).

## Functions

One dimension, signature `(items DOUBLE[], capacity DOUBLE)`:

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_pack_next_fit` | Keeps only the last opened bin, in the given order | The deliberately weak, cheapest member: a baseline to move away from |
| `opt_pack_first_fit_decreasing` | Largest first, into the first bin it fits | Fast and usually close; provably up to 11/9 of optimal and stalls on triplet instances |
| `opt_pack_best_fit_decreasing` | Largest first, into the fullest bin it fits | Same weakness as first-fit-decreasing on triplets |
| `opt_pack_worst_fit_decreasing` | Largest first, into the emptiest bin it fits | Balanced loads; usually more bins than best-fit |
| `opt_pack_local_search` | First-fit-decreasing, then dissolves bins by relocating items | Slower; does not beat the greedy members on triplet instances |
| `opt_pack_bin_completion` | Seeds a bin with the largest item, searches all companion pairs | Recovers exact three-per-bin fills; O(n^2) per bin, not exhaustive, not optimal in general |
| `opt_pack_best_of` | Runs every member, keeps the fewest bins | Costs the sum of the parts; never loses to a member |
| `opt_pack_by` | Table macro: one row per item (`assignment` schema) | Default algorithm `best_of`; `group_col` packs each group separately |
| `opt_pack_objectives_by` | Table macro: `bins_used`, `bound`, `gap`, `proven_optimal` per group and algorithm | Comparing members |

Several dimensions (e.g. vCPU and RAM), signature `(sizes DOUBLE[][], capacity DOUBLE[])`:

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_pack_vector_next_fit` | Next-fit in the given order, fits in every dimension | The deliberately weak member |
| `opt_pack_vector_first_fit_decreasing` | Largest normalized size first, first bin that fits | Fast; blind to how dimensions complement each other |
| `opt_pack_vector_exact` | MIP (HiGHS) | **Refused above 40 items**; at `anofox_optimize_time_limit` returns `feasible` (machine-dependent) |
| `opt_pack_vector_best_of` | next_fit, first_fit_decreasing and, within 40 items, exact | Never loses to a member; above 40 items heuristic |
| `opt_pack_vector_by` | Table macro: one row per item and dimension; capacities in a `(dim, capacity)` table | Default algorithm `best_of` |
| `opt_pack_vector_objectives_by` | Table macro: the summary per algorithm | Comparing members |

## The certificate

Every result ends with `guarantee, bound, gap`. For packing, `bound` is a **lower** bound on the bins:
the L1 bound `ceil(sum of sizes / capacity)` (for vectors, the largest over dimensions). `guarantee` is
`exact` (gap 0) when `bins_used` meets it, else `heuristic` with `gap = (bins_used - bound) / bins_used`.
The L1 bound is weak when many items exceed half a bin, so a heuristic gap can overstate the true
distance. `opt_pack_vector_exact` adds `feasible` (stopped at the time limit) and `refused` (over 40
items, every other field NULL).

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_packing_examples.sql`](synthetic_packing_examples.sql) | Pallet loading at two docks (Falkenauer-style triplets, optimum 20 and 12 by construction) and VM placement (30 VMs, optimum 10 by construction); every member, `_by`, `_objectives_by`, and the certificate, with 43 checks | Synthetic, deterministic |

On the 60-carton dock: `next_fit` 25 pallets, `first_fit_decreasing` / `best_fit_decreasing` /
`worst_fit_decreasing` 24, `local_search` 23, `bin_completion` and `best_of` 20 (the optimum).
On the VMs: `next_fit` 17 hosts, `first_fit_decreasing` 13, `exact` and `best_of` 10 (the optimum).

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/packing/synthetic_packing_examples.sql
```

A query whose result row is made only of booleans is a check; the example is broken if any is false.

---

## Usage

### Scalar members: same signature, different method

```sql
SELECT opt_pack_next_fit(list(size ORDER BY carton_id), 1000.0).bins_used AS next_fit,
       opt_pack_first_fit_decreasing(list(size ORDER BY carton_id), 1000.0).bins_used AS ffd,
       opt_pack_best_of(list(size ORDER BY carton_id), 1000.0) AS best_of
FROM cartons;
```

### Long form, compare members, check feasibility in item order

```sql
-- One row per item and algorithm, each warehouse packed separately.
SELECT warehouse_id, model_id, count(DISTINCT bin) AS bins, any_value(guarantee) AS guarantee
FROM opt_pack_by('items', 'item_id', 'size', 1000.0, group_col := 'warehouse_id',
                 algorithms := ['next_fit', 'bin_completion', 'best_of'])
GROUP BY ALL ORDER BY ALL;

-- A check: no bin over capacity, summed in item order with list_sum.
SELECT max(load) <= 1000.0 AS every_bin_within_capacity
FROM (SELECT warehouse_id, model_id, bin, list_sum(list(size ORDER BY item)) AS load
      FROM opt_pack_by('items', 'item_id', 'size', 1000.0, group_col := 'warehouse_id',
                       algorithms := ['next_fit', 'bin_completion', 'best_of'])
      GROUP BY ALL);
```

### Vector packing: VMs over vCPU and RAM

```sql
SELECT model_id, metric, value
FROM opt_pack_vector_objectives_by('vm_demand', 'vm', 'resource', 'amount', 'host_size',
                                   algorithms := ['next_fit', 'first_fit_decreasing', 'best_of'])
WHERE metric IN ('bins_used', 'bound', 'proven_optimal')
ORDER BY model_id, metric;
```
