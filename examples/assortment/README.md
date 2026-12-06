# Assortment Examples

> **Which products get a slot on a shelf with too few slots** — when the demand of a product you drop, or list, moves to its substitutes.

This folder contains a runnable, self-checking SQL walkthrough of the `opt_assortment_*` family on a
grocery chilled shelf (12 SKUs: yoghurts, milks and desserts, 6 slots; from
`test/sql/usecase_assortment.test`) and an 8-SKU freezer with 3 slots. Every shelf is scored under
both economics in plain SQL (C(12,6) = 924 and C(8,3) = 56 full shelves, plus partial ones), without
calling the extension.

## Two economics, one required argument

Every member takes `demand_on_delist` as a **required** argument with no default, because the same
data answers two opposite questions and nothing in it says which one you mean:

| `demand_on_delist` | A listed product earns | The optimal chilled shelf |
|---|---|---|
| `'cannibalize'` | margin × (its demand − what the OTHER LISTED products take from it) | two yoghurts, two milks, two desserts: 789.8 |
| `'recapture'` | margin × its full demand + the demand DELISTED products hand to it, at its own margin | every dessert as a demand sink: 2010.7 |

**Asking the wrong question is worse than not optimizing.** The shelf that is optimal under
`'recapture'`, judged under `'cannibalize'`, captures **508.8**, below the 574.4 of the plain top
margin×demand ranking. A live search that optimized one model while being scored on the other
converged below that ranking in 6 of 6 runs. The value is matched ignoring case and surrounding
blanks; anything else (`'cannibalise'`) is an error, and the result echoes it.

## Functions

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_assortment_top_margin` | Lists the top products by margin × demand, ignoring where demand moves | **Deliberately weak**: 574.4 and 1254.425 on the chilled shelf, 27% and 38% short of the optima |
| `opt_assortment_greedy_marginal` | Adds whichever product raises the captured margin most, until the shelf is full or nothing helps | Optimal on the chilled shelf; stops at 1735.8 against 1993.78 in the freezer (cannibalize) |
| `opt_assortment_local_search` | Greedy, then swaps a listed product for an unlisted one while that helps | Reaches every optimum here; still a local optimum in general, quadratic per improving pass |
| `opt_assortment_best_of` | Runs every member above under the chosen model, returns the highest captured margin | The default |
| `opt_assortment_by` | Table macro, one row per product with `listed` and `demand_on_delist` | A product table plus a `from_id, to_id, value` substitution table (value = the fraction of `from_id`'s demand that moves to `to_id`) |
| `opt_assortment_objectives_by` | Table macro, one row per (member, metric) | Compare members: `captured_margin`, `items_listed`, `bound`, `gap`, `proven_optimal` |

The substitution matrix of the scalar members is n×n, flattened **row-major**:
`substitution[j*n+i]` is the fraction of product `j`'s demand that moves to product `i`. A member
lists at most `max_listed` products and may list fewer when no addition helps.

**Certificate.** Every result ends with `guarantee, bound, gap`. No assortment member proves
optimality or computes a bound: `guarantee` is always `'heuristic'` and `bound` and `gap` are NULL,
even when the shelf is optimal (as every best_of shelf here is). On a small shelf, enumerate, as the
script does.

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_assortment_examples.sql`](synthetic_assortment_examples.sql) | Chilled shelf and freezer, every shelf enumerated under both models; every member, the wrong-model failure, `_by` and `_objectives_by`, the certificate, 27 checks | Synthetic, deterministic (chilled shelf from `test/sql/usecase_assortment.test`) |

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/assortment/synthetic_assortment_examples.sql
```

A row made only of booleans is a check; every column must read `true`.

---

## Usage

### The same shelf, two economics

```sql
-- Three products: margins, demands and who substitutes for whom (row-major, from -> to).
-- C (margin 8, demand 20) catches 60% of A's demand and 50% of B's. With 2 slots,
-- 'cannibalize' lists A and B (680); 'recapture' lists A and C, C as a sink for B (1260).
SELECT x AS demand_on_delist,
       opt_assortment_top_margin(m, d, s, 2, x).listed      AS top_margin_shelf,
       opt_assortment_best_of(m, d, s, 2, x).listed         AS best_shelf,
       opt_assortment_best_of(m, d, s, 2, x).captured_margin AS captured_margin
FROM (SELECT [5.0, 3.0, 8.0] AS m, [100.0, 120.0, 20.0] AS d,
             [0.0, 0.2, 0.6,
              0.2, 0.0, 0.5,
              0.0, 0.0, 0.0] AS s),
     (VALUES ('cannibalize'), ('recapture')) t(x);
```

### A shelf from tables

```sql
-- products(sku, margin, demand), substitution(from_id, to_id, value); 3 slots.
SELECT model_id, list(item ORDER BY item) FILTER (WHERE listed) AS shelf, any_value(demand_on_delist) AS model
FROM opt_assortment_by('products', 'sku', 'margin', 'demand', 'substitution', 3,
                       demand_on_delist := 'recapture', algorithms := ['top_margin', 'best_of'])
GROUP BY model_id ORDER BY model_id;
```

### Compare members

```sql
SELECT model_id, metric, value
FROM opt_assortment_objectives_by('products', 'sku', 'margin', 'demand', 'substitution', 3,
                                  demand_on_delist := 'cannibalize',
                                  algorithms := ['top_margin', 'greedy_marginal', 'local_search', 'best_of'])
WHERE metric IN ('captured_margin', 'items_listed', 'proven_optimal')
ORDER BY model_id, metric;
```
