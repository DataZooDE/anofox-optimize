# Waves Examples

> **Which pick wave each order goes in** — capacity per wave, urgent orders first.

This folder contains a runnable, self-checking SQL walkthrough of the `opt_wave_*` family: a
warehouse releases orders to the pickers in waves of one 1.0 m³ cart each, orders cannot be split,
and the objective is the **priority-weighted mean wave**, `sum(wave * priority) / sum(priority)`,
lower is better. Two zones: ambient (10 orders) and chilled (9 orders in multiples of 0.1 m³, where
floating point decides what fits). Both optima (70/47 ≈ 1.4894 and 53/35 ≈ 1.5143) are proven in plain
SQL by a dynamic program over (released orders, carts used), without calling the extension.

## Functions

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_wave_as_given` | Fills waves in the order given | **Deliberately weak** baseline: 2.51 (ambient) and 2.17 (chilled) against optima of 1.49 and 1.51 |
| `opt_wave_fewest_waves` | Largest orders first, minimizing the NUMBER of waves | **Optimizes the wrong quantity, on purpose.** Meets the volume bound (4 carts) and is the worst member in both zones: 3.11 and 2.63 |
| `opt_wave_priority_first` | Highest priority first | Targets the objective directly; can waste capacity when an urgent order is large. Optimal in ambient here, 1.5714 vs 1.5143 in chilled |
| `opt_wave_priority_density` | Highest priority per m³ first | Usually better than priority_first when sizes vary widely; here 1.5106 vs 1.4894 in ambient, tied in chilled |
| `opt_wave_best_of` | Runs every member, returns the lowest weighted mean wave | The default; optimal in ambient, 3.8% above the optimum in chilled |
| `opt_wave_by` | Table macro, one row per order with its `wave` | Grouped instances from a table; one `capacity` for all groups |
| `opt_wave_objectives_by` | Table macro, one row per (member, metric) | Compare members: `avg_weighted_wave`, `waves_used`, `bound`, `gap`, `proven_optimal` |

**Feasibility.** A wave fits when its sizes, **summed in input (item) order with `list_sum` in
doubles**, are at most the capacity, with no tolerance. The order matters: chilled orders 2001..2004
hold 0.4, 0.2, 0.3 and 0.1 m³, which sum to 1.0000000000000002 in that order but exactly 1.0
smallest first, so they do not share a cart. Check results the same way; an unordered SQL `sum()`
has no defined order. An order larger than the capacity is an error (`cannot be batched`).

**Fewer waves is not better service.** `ceil(total / capacity)` is a lower bound on the number of
waves (4 in both zones). `fewest_waves` meets it, yet the ambient optimum uses **5** carts so the
small urgent orders can go first.

**Certificate.** Every result ends with `guarantee, bound, gap` on `avg_weighted_wave`. `bound` is a
**lower** bound from the fractional relaxation (orders split across waves, highest priority per unit
filled first); `gap = (avg_weighted_wave - bound) / max(avg_weighted_wave, 1)`. No member is exact:
`guarantee` reads `'exact'` only when the waves meet the bound, which they do not here (bounds 1.3823
and 1.4784 against optima 1.4894 and 1.5143). All members are linear or n log n; no size refusal.

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_waves_examples.sql`](synthetic_waves_examples.sql) | Two zones, DP-proven optima; every member on scalars, ordered-sum feasibility, `_by` and `_objectives_by`, the certificate and the floating-point trap, 25 checks | Synthetic, deterministic |

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/waves/synthetic_waves_examples.sql
```

A row made only of booleans is a check; every column must read `true`.

---

## Usage

### Spread on eight orders

```sql
-- orders(order_id, lines, priority): pick capacity 40 lines per wave.
WITH o AS (SELECT list(lines ORDER BY order_id) AS s, list(priority ORDER BY order_id) AS p FROM orders)
SELECT opt_wave_as_given(s, p, 40.0).avg_weighted_wave        AS as_given,
       opt_wave_fewest_waves(s, p, 40.0).avg_weighted_wave    AS fewest_waves,
       opt_wave_priority_density(s, p, 40.0).avg_weighted_wave AS priority_density,
       opt_wave_best_of(s, p, 40.0).wave                      AS best_waves,
       opt_wave_best_of(s, p, 40.0).avg_weighted_wave         AS best_of
FROM o;
```

### Waves from a table, every cart checked in item order

```sql
CREATE TABLE chilled_orders AS
SELECT * FROM (VALUES (2001, 0.4, 7.0), (2002, 0.2, 2.0), (2003, 0.3, 3.0), (2004, 0.1, 1.0),
                      (2005, 0.6, 2.0), (2006, 0.3, 6.0)) AS t(order_id, volume, priority);

SELECT model_id, wave, list(item ORDER BY item) AS orders,
       list_sum(list(size ORDER BY item)) <= 1.0 AS cart_fits
FROM opt_wave_by('chilled_orders', 'order_id', 'volume', 'priority', 1.0,
                 algorithms := ['as_given', 'best_of'])
GROUP BY model_id, wave ORDER BY model_id, wave;
```

### Compare members and read the certificate

```sql
SELECT model_id, metric, value
FROM opt_wave_objectives_by('chilled_orders', 'order_id', 'volume', 'priority', 1.0,
                            algorithms := ['as_given', 'fewest_waves', 'priority_first', 'best_of'])
ORDER BY model_id, metric;
```
