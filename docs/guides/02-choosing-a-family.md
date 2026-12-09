# Choosing a Family

> Match the shape of your decision to the right function — including the two
> cases where picking wrong is silent and expensive.

**Use this guide to:**
- Identify your decision shape
- Pick between members of a family
- Avoid the two mistakes that used to produce confidently wrong answers, and read the guards that now stop them

## Identify the shape, not the domain

The families are named after decision shapes, not industries. A hospital
allocating theatre slots and a factory sequencing a press line are the same
problem.

| Shape | You are choosing | Family |
|---|---|---|
| Partition into groups under a capacity | which group each item goes in | `pack_*` |
| Subset under one capacity | in or out | `knapsack_*` |
| Partition into ordered groups, earlier is better | which wave each item goes in | `wave_*` |
| Permutation, cost between neighbours | what follows what | `sequence_*` |
| Permutation, due dates and setups | what follows what, against deadlines | `schedule_*` |
| Subset of size ≤ k, items interact | which to keep | `assortment_*` |
| Subset of size ≤ k plus continuous weights | which, and how much of each | `portfolio_*` |

## Choosing within a family

Every family has the same structure: several named algorithms plus a
`best_of` that runs them all and returns the winner.

**Default to `best_of`.** It cannot lose to any member it runs, and for the
sizes these functions handle the cost of running all of them is rarely the
bottleneck. One exception: scheduling's `best_of` does not use
`schedule_exact`'s order (which is exponential to find) and can lose to it, so
with at most 14 jobs ask for `schedule_exact` as well. With at most 10 jobs its
`bound` already is the optimum, so a `gap` above 0 shows the loss.
Sequencing's `best_of` does the opposite: up to 15 jobs it runs
`sequence_exact` and is proven; above 15 it returns the best heuristic, which
on one-way setups can be twice the optimum.

Reach for a specific member when you need something `best_of` cannot express:

| You need | Use |
|---|---|
| The proven optimum, small instance | `knapsack_best_of` (within its DP limits), `schedule_exact`, `sequence_exact` (or `sequence_best_of`, ≤ 15 jobs) |
| A deliberately weak baseline to beat | `pack_next_fit`, `portfolio_top_return`, `assortment_top_margin` |
| Speed on very large inputs | the greedy members (`*_greedy_*`, `*_first_fit_*`) |
| To reproduce an incumbent policy | `sequence_as_given`, `wave_as_given` |

The weak members are in the library on purpose. If you are evaluating whether
optimization is worth it at all, you need something honest to compare
against, and "what we do today" is usually a greedy rule.

## Two ways to pick wrong silently — and the guards that now stop them

Both mistakes below used to return a confident, valid-looking answer to the
wrong question. Each now has a guard: the function refuses to guess, and the
error tells you what to say instead.

### 1. Assortment: what happens to the demand of a product you drop?

One family, `assortment_*`, scores a shelf under two opposite economics, and
nothing in your data says which one you mean. So you must say it: the scalar
members take a required fifth argument and `opt_assortment_by` /
`opt_assortment_objectives_by` a required `demand_on_delist :=`.

| | `demand_on_delist := 'cannibalize'` | `demand_on_delist := 'recapture'` |
|---|---|---|
| Question | which products to stock when they steal from each other | which survivors soak up demand when we drop products |
| A listed product earns | margin × (demand − what other **listed** products take) | margin × demand, **in full** |
| Plus | — | demand handed over by **delisted** products, at the listed product's margin |
| Listing a near-duplicate | destroys value | is neutral |
| A high-margin, low-demand item | rarely worth a slot | can be worth a slot purely as a recapture sink |

**The guard.** There is no default. Leaving `demand_on_delist` out of
`opt_assortment_by` is an error that names both values; the scalar members
do not bind without it. Any other value is an error too — the British
spelling included, and the message names `'cannibalize'`. Case and
surrounding blanks are forgiven. The value you chose comes back in the result
struct and in a `demand_on_delist` column of the long form, so a stored
answer says which question it answered.

```sql
SELECT opt_assortment_best_of([5.0, 3.0, 8.0], [100.0, 120.0, 20.0],
                              [0.0, 0.0, 0.5, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0], 2,
                              'recapture') AS shelf;
```

Getting this backwards is worse than not optimizing. On a real 14-product
instance, optimizing cannibalization against a recapture objective scored
**1433** where a trivial top-margin ranking scored **1741** and the optimum
was **3888** — it actively steered away from the answer. The test
`usecase_assortment.test` rebuilds the effect on a 12-product chilled shelf:
the recapture-optimal shelf, judged as cannibalization, captures 508.8 against
the top-margin ranking's 574.4 and the optimum's 789.8.

Ask yourself: *when I drop a product, does its demand disappear, or move?*
If it moves to the survivors, you want `'recapture'`.

Until this release the two models were two families with identical
signatures, which is how a search called the wrong one in 6 of 6 runs. The
old names are gone; replace them like this:

| Removed | Now |
|---|---|
| `opt_assortment_recapture_top_margin`, `anofox_optimize_assortment_recapture_top_margin` | `opt_assortment_top_margin(…, 'recapture')` |
| `opt_assortment_recapture_greedy_marginal`, `anofox_optimize_assortment_recapture_greedy_marginal` | `opt_assortment_greedy_marginal(…, 'recapture')` |
| `opt_assortment_recapture_local_search`, `anofox_optimize_assortment_recapture_local_search` | `opt_assortment_local_search(…, 'recapture')` |
| `opt_assortment_recapture_best_of`, `anofox_optimize_assortment_recapture_best_of` | `opt_assortment_best_of(…, 'recapture')` |
| `opt_assortment_recapture_by`, `anofox_optimize_assortment_recapture_by` | `opt_assortment_by(…, demand_on_delist := 'recapture')` |
| `opt_assortment_recapture_objectives_by`, `anofox_optimize_assortment_recapture_objectives_by` | `opt_assortment_objectives_by(…, demand_on_delist := 'recapture')` |
| a four-argument `opt_assortment_<member>(…)` | the same call with `'cannibalize'` as the fifth argument |

### 2. Sequencing vs scheduling

Both order jobs. They optimize different things.

| | `sequence_*` | `schedule_*` |
|---|---|---|
| Minimizes | total changeover cost | priority-weighted tardiness |
| Knows about due dates | no | yes |
| Use when | changeovers dominate and everything is due "whenever" | deadlines matter |

If you have due dates and use `sequence_*`, you will get a beautifully
efficient order that misses them.

**The guard.** `opt_sequence_by` and `opt_sequence_objectives_by` look at the
columns of your data before solving. A column named `due`, `due_date` or
`deadline`, in any case, is taken as a sign that deadlines matter, and the
call stops with an error that names `schedule_by`. If the due dates really
do not matter for this run — you only want the cheapest changeover order —
say so with `ignore_due := true`:

```sql
SELECT position, item, setup
FROM opt_sequence_by('jobs', 'job', 'setup_costs_pairs', ignore_due := true)
ORDER BY position;
```

The guard reads column names only. It cannot see a due date stored under
another name, and the scalar `opt_sequence_*` members, which take a bare
matrix, have no columns to look at.

## Matrix-shaped inputs

`sequence_*`, `schedule_*`, `assortment_*` and `portfolio_*` take a matrix
flattened **row-major**. Most tables store these as `(from, to, value)`
triples, so build the matrix with:

```text
opt_matrix_from_triples(list(from_idx), list(to_idx), list(value), n, index_base)
```

`index_base` is subtracted from your ids: pass `1` for ids numbered from 1,
`0` for ids numbered from 0. Missing cells become 0; duplicates raise rather than silently
keeping the last one. See [Working With Your Tables](03-working-with-your-tables.md).

### One option per unit, shared budgets — `mckp_*`

| Shape | You are choosing | Family |
|---|---|---|
| One of several options per unit, under one or more shared budgets | which option each unit takes | `mckp_*` |

A spend level per region, a lever per warehouse, a service level per shipment
group. `knapsack_*` would choose items independently, so it could take two
levels for one region or none; `mckp_*` takes exactly one per unit. Give a unit
an explicit "do nothing" option (value 0, cost 0) if it may stay as it is.

- `mckp_greedy_incremental` is the deliberately weak baseline (the classical LP
  greedy: it stops at the first upgrade that does not fit).
- `mckp_exact` is a DP for one budget with whole-number costs, otherwise a MIP,
  refused above 20000 options; `mckp_best_of` still answers there.
- `shadow_price` is the LP relaxation's dual per budget, not the integer plan's
  marginal value.

See [the mckp guide](families/mckp.md).

### How much to make in each period — `lotsize_*`

Demand per item and period, setup and holding costs, a capacity per resource
and period: capacitated lot sizing. `lot_for_lot` is the weak baseline,
`silver_meal_capacitated` the heuristic, `exact` the MIP (5000-variable limit),
`best_of` the default. Optional: a BOM (dependent demand inside the model) and
demand scenarios (a two-stage plan optimal for the sample of scenarios given).
See [the lot sizing guide](families/lotsize.md).

### Allocation — `transport_*`

| Shape | You are choosing | Family |
|---|---|---|
| Split a scarce supply over lanes to sinks | how much goes down each lane | `transport_*` |

Pick the **objective** first — it is an argument, and the three disagree:
`'min_cost'` (ship the most, then cheapest), `'max_priority_fill'` (most
priority-weighted units first) or `'fair_share'` (highest lowest fill rate
first); each then ships the most and at least cost. `single_source := true`
serves each sink from one source and needs `transport_mip` or
`transport_best_of`; `transport_lp` refuses it. `transport_proportional`
(pro-rata) and `transport_priority_fill` are the deliberately weak baselines.
See [the allocation guide](families/transport.md).

```sql
SELECT model_id, round(sum(cost), 2) AS freight
FROM opt_transport_by('brake_plants', 'brake_customers', 'brake_freight',
                      algorithms := ['proportional', 'best_of'])
GROUP BY model_id ORDER BY model_id;
```

## More than one capacity

If an item uses several resources at once — weight **and** volume, CPU **and**
RAM — use `knapsack_md_*` (choose items for one container) or `pack_vector_*`
(fewest identical containers for all items) rather than `knapsack_*` / `pack_*`,
which would check one dimension and overfill another. See
[the multidim guide](families/multidim.md).

```sql
SELECT opt_pack_vector_best_of([[6.0, 1.0], [1.0, 6.0], [5.0, 5.0]], [7.0, 7.0]).bins_used AS hosts;
```

## Sizes and limits

| Family | Practical size | Notes |
|---|---|---|
| `pack_*`, `wave_*`, `knapsack_greedy_*` | large | linear or n log n |
| `knapsack_best_of` (alias `knapsack_exact`) | moderate | pseudo-polynomial in capacity; past its limits, greedy |
| `sequence_*` heuristics, `assortment_*`, `portfolio_*` | moderate | quadratic per improving pass |
| `sequence_exact` (and `sequence_best_of`'s proof) | **≤ 15 jobs** | exponential; above, `guarantee = 'refused'` (best_of falls back to its heuristics) |
| `schedule_exact` | **≤ 14 jobs** | exponential; refuses beyond, naming the fallback |

Functions that would blow up refuse (`guarantee = 'refused'`, every other
field NULL, or an error naming the alternative) rather than running until you
kill the query.
