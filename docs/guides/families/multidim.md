# Several capacities at once: `knapsack_md_*` and `pack_vector_*`

A truck has a weight limit **and** a volume limit. A host has CPU **and** RAM.
The one-dimensional families (`knapsack_*`, `pack_*`) see one of them; these two
families check every dimension:

| family | decision | objective | weak member | exact member's limit |
|---|---|---|---|---|
| `knapsack_md_*` | which items to take | most total value | `greedy_dominant` | 100 items |
| `pack_vector_*` | which bin each item goes in | fewest bins | `next_fit` | 40 items |

Every dimension is a hard, independent capacity: nothing trades kilograms for
cubic metres. A selection or a bin **fits** when, in every dimension, its sizes
summed in item order in doubles (`list_sum` over the items in id order) are at
most that dimension's capacity, with no tolerance.

## Signatures

```text
opt_knapsack_md_<member>(values DOUBLE[], weights DOUBLE[][], capacity DOUBLE[])
  -> STRUCT(selected BOOLEAN[], total_value DOUBLE, total_weight DOUBLE[],
            guarantee VARCHAR, bound DOUBLE, gap DOUBLE)

opt_pack_vector_<member>(sizes DOUBLE[][], capacity DOUBLE[])
  -> STRUCT(bins_used BIGINT, assignment BIGINT[], loads DOUBLE[][],
            guarantee VARCHAR, bound DOUBLE, gap DOUBLE)
```

`weights` and `sizes` are `[item][dimension]`; `capacity` has one entry per
dimension, in the same order. `total_weight` is one sum per dimension, `loads`
is `[bin][dimension]`, `assignment` a 1-based bin per item.

```sql
SELECT opt_knapsack_md_greedy_dominant([6.0, 6.0, 10.0], [[5.0, 1.0], [1.0, 5.0], [4.0, 4.0]], [6.0, 6.0]).total_value AS dominant,
       opt_knapsack_md_best_of([6.0, 6.0, 10.0], [[5.0, 1.0], [1.0, 5.0], [4.0, 4.0]], [6.0, 6.0]).total_value AS best;
-- dominant 10 (takes the balanced item first), best 12 (the two complementary ones)
```

```sql
SELECT opt_pack_vector_best_of([[6.0, 1.0], [1.0, 6.0], [5.0, 5.0]], [7.0, 7.0]) AS r;
-- 2 bins: [6,1] with [1,6] fills [7,7], [5,5] alone
```

## Members

**`knapsack_md_*`**

- `greedy_dominant` — the deliberately weak member. Value per *largest*
  normalized weight (weight / capacity, maximized over dimensions), taken while
  it fits. It looks at one dimension per item, so it misses complementary items:
  on the truck fixture it loads 1102 of an optimal 1677.
- `greedy_surrogate` — solves the LP relaxation and weighs each dimension by
  the dual price of its capacity, then takes items by value per surrogate
  weight. A dimension the LP leaves slack costs nothing. 1534 on the same truck;
  still a heuristic, and it can lose to `greedy_dominant` on other instances.
- `exact` — a MIP (HiGHS). Above 100 items it returns `guarantee = 'refused'`
  with every other field NULL.
- `best_of` — the most valuable of the three (exact only within its limit).

**`pack_vector_*`**

- `next_fit` — the deliberately weak member: the given order, only the last
  bin is ever open.
- `first_fit_decreasing` — sorted by the largest normalized size (ties: the
  sum of normalized sizes, then item order), each item into the first bin it
  fits. It ignores how dimensions complement each other.
- `exact` — returns `first_fit_decreasing` when that already meets the bound;
  otherwise a short MIP attempt at exactly the bound's bin count, then the full
  MIP up to `first_fit_decreasing`'s count. Above 40 items: `refused`.
- `best_of` — the fewest bins of the three (exact only within its limit).

## Certificates

Every result ends with `guarantee, bound, gap`:

- knapsack: `bound` is the LP relaxation's value (an upper bound; the smallest
  single-dimension fractional bound if the LP is not solved).
- packing: `bound` is the largest over dimensions of `ceil(total / capacity)`
  (the L1 bound). It ignores how dimensions interact, so a packing above it is
  not necessarily suboptimal: `guarantee = 'heuristic'` then means *unproven*,
  not *bad*.

An answer that meets its bound is reported as `exact`. A solver answer whose
tolerance let a dimension run over (0.1 + 0.2 + 0.3 is over 0.6 in doubles) is
repaired by the item-order rule and then reported as `heuristic`, never as
`exact`. Hitting `anofox_optimize_time_limit` gives `feasible` with the
solver's bound; that answer may differ between machines.

## From your tables: one row per item and dimension

The producers take long-form data — one row per item and dimension — and a
capacity table with the fixed columns `(dim, capacity)`, one row per dimension:

```sql
SELECT model_id, bin, item, dim, size, capacity
FROM opt_pack_vector_by('vm_demand', 'vm', 'resource', 'amount', 'host_size',
                        algorithms := ['next_fit', 'best_of'])
ORDER BY row_order;
```

```sql
SELECT model_id, metric, value
FROM opt_knapsack_md_objectives_by('consignment_dims', 'item', 'dim', 'value', 'amount', 'truck',
                                   algorithms := ['greedy_dominant', 'greedy_surrogate', 'best_of'])
ORDER BY row_order;
```

- Every item needs a row for every dimension in the capacity table (0 where it
  uses none); a missing row, a dimension not in the capacity table, a repeated
  (item, dimension) and, for the knapsack, a value that differs between an
  item's rows are each an error.
- The capacity table applies to every group (`group_col`).
- Dimensions are ordered by `dim`, items by the item column.
- `guarantee, bound, gap` are repeated on every row, right before `row_order`.
- `_objectives_by` reports `bins_used` (or `items_selected`, `total_value`)
  plus `bound`, `gap` and `proven_optimal` (1.0 / 0.0).

## Checking a result yourself

Feasibility in every dimension, from the long form, with the same ordered sum
the functions use:

```sql
WITH placed AS (FROM opt_pack_vector_by('vm_demand', 'vm', 'resource', 'amount', 'host_size',
                                        algorithms := ['next_fit', 'first_fit_decreasing', 'best_of']))
SELECT bool_and(load <= cap) AS every_host_fits
FROM (SELECT model_id, bin, dim, any_value(capacity) AS cap, list_sum(list(size ORDER BY item)) AS load
      FROM placed GROUP BY ALL);
```

## Limits and weaknesses

- `knapsack_md_exact`: 100 items; `pack_vector_exact`: 40 items. Above them,
  `refused`; use `best_of`, which then returns its best heuristic answer.
- The vector-packing MIP can be slow to prove optimality when the L1 bound is
  below the optimum; it then stops at the time limit.
- The greedy knapsack members never take an item of value <= 0.
- An item over the capacity in any dimension is an error for `pack_vector_*`
  (no packing exists); for `knapsack_md_*` it is simply never taken.
- Bins are identical. Different host types are not modelled.
