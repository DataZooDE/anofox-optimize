# Allocation — `transport_*`

> Split a scarce supply across customers over lanes: at least freight, by
> priority, or fairly — and see what one more unit at each source is worth.

**Use this guide to:**
- Put an allocation (force majeure, plant-to-customer, warehouse-to-store) into the family's arguments
- Pick the objective and the member, knowing what each one actually does
- Read the shadow price and check a plan yourself

## The decision

Sources have a supply, sinks have a demand and a priority, lanes connect a
source to a sink at a cost per unit. A source-sink pair without a lane cannot
ship, a lane has no capacity of its own, and **unmet demand is allowed** —
under a shortage that is the point. Because nothing forces a delivery, every
instance is feasible: `violated` is always NULL.

```text
opt_transport_<member>(supply DOUBLE[], demand DOUBLE[], priority DOUBLE[],
                       lane_source BIGINT[], lane_sink BIGINT[], lane_cost DOUBLE[],
                       objective VARCHAR, single_source BOOLEAN)
  -> STRUCT(flow DOUBLE[],          -- per lane
            unmet DOUBLE[],         -- per sink: demand - received
            shadow_price DOUBLE[],  -- per source; NULL for the baselines
            total_cost DOUBLE, fill_rate DOUBLE[], min_fill DOUBLE,
            status VARCHAR, violated VARCHAR,
            guarantee VARCHAR, bound DOUBLE, gap DOUBLE)
```

`lane_source[k]` and `lane_sink[k]` are 1-based positions in `supply` and
`demand`; a (source, sink) pair may appear once. `fill_rate` is received /
demand (1.0 for a sink with no demand); `min_fill` is its minimum.

## The objectives

Every objective is lexicographic and ends the same way: once its own goal is
met, **ship as much as the lanes allow, then at the least cost.** The solver
members (`lp`, `mip`, and `best_of` through them) leave no supply idle that a
lane could deliver. The baselines ignore the objective: `proportional` with
`single_source` serves each customer over one lane only and can leave supply
unshipped (558 of 588 brake sets in the example).

| `objective` | 1st | 2nd | 3rd | `bound`/`gap` are on |
|---|---|---|---|---|
| `'min_cost'` | most units delivered | least cost | | `total_cost` |
| `'max_priority_fill'` | most priority-weighted units (Σ priority × received) | most units | least cost | the priority-weighted units |
| `'fair_share'` | highest lowest fill rate over sinks with demand | most units | least cost | `min_fill` |

`priority` is the value of one delivered unit at that sink, so
`max_priority_fill` serves a priority-5 customer before a priority-1 one
whatever the freight. `min_cost` ignores priority entirely. `fair_share`
gives everyone the same fill rate where the lanes allow it; with every lane
present that rate is total supply / total demand.

`single_source := true` serves every sink from at most one source (a customer
who will not accept split deliveries). It is a whole-lane choice, which an LP
cannot make: `lp` refuses it, `mip` and `best_of` solve it.

## The members

| Member | What it does | Weakness |
|---|---|---|
| `proportional` | Pro-rata: each source splits its supply over its lanes in proportion to the sinks' demand; a sink offered more than its demand scales down | Deliberately weak. Blind to cost, priority and objective: fair on a complete lane set, but it pays freight on every long haul |
| `priority_fill` | Sinks in descending priority each take what they can, cheapest lane first | Deliberately weak greedy. Starves the lowest priorities (bad for `fair_share`) and never leaves a cheap lane to a later sink that needs it more |
| `lp` | One HiGHS LP per stage of the objective, each holding the earlier stages at their optimum | Fractional quantities; refuses `single_source`; refused above 100000 lanes |
| `mip` | The same stages as a MIP: whole-unit quantities, one binary per lane with `single_source` | Whole units are a real restriction (10 units over four sinks of 3 cannot be 2.5 each, a sink of 0.5 gets nothing); refused above 20000 columns |
| `best_of` | The best of `lp` (`mip` with `single_source`), `proportional` and `priority_fill` under the objective's ranking; the solver member wins ties | In practice the solver member, except when it is refused, stopped by `anofox_optimize_time_limit`, or held back by whole units |

The baselines report `guarantee = 'heuristic'` with a bound from the
objective's LP — the one `lp` solves (one LP per stage); with `single_source`,
its relaxation without the one-source rule. The bound is NULL above 100000
lanes, when the LP is stopped by the time limit, and for `min_cost` with
`single_source` (the relaxation ships more, so its cost bounds nothing). It is
on the objective's headline only, so read it with the lexicographic order in
mind: under `min_cost` it is the least cost of shipping **the most** units, and
a baseline that ships less can cost less than it; under `fair_share` pro-rata
meets the `min_fill` bound on the brake fixture (gap 0) while paying 9,807.09
of freight against 5,075.60. A baseline is `'exact'` only when it matches the
LP on every stage of the objective. A solver member
reports `'exact'` with `gap = 0` when every stage was proven optimal; a stage
stopped by the time limit gives `'feasible'` with no bound (and an answer that
may differ between machines). A refused call returns `guarantee = 'refused'`
and `status = 'refused: <reason>'`, every other field NULL.

## The shadow price

`shadow_price[i]` is the change in `total_cost` for one more unit of supply at
source `i`, everything re-optimised under the same objective. Under a shortage
one more unit is delivered, so the price is the freight of the cheapest way to
use it — a plant with a low price is the cheap place to add capacity. It comes
from the LP duals, chained through the stages (the envelope theorem: stage
`k`'s optimum moves by its own supply dual plus, for each earlier stage it
holds, that hold row's dual times the earlier stage's own movement). Two
limits:

- It is a slope: it holds for small changes, and at a breakpoint (a plant
  whose supply exactly matches what it ships somewhere) it is one side's slope.
- For `mip` it is the LP's over the lanes the MIP chose, with quantities
  continuous; it ignores whole-unit rounding.

## Example: brake sets under force majeure

588 brake sets this week against 735 ordered, three plants, six customers
(the tables are in `scripts/doc_snippets/fixtures.sql`).

```sql
SELECT model_id, sum(flow) AS shipped, round(sum(cost), 2) AS freight, round(min(fill_rate), 3) AS worst_fill
FROM opt_transport_by('brake_plants', 'brake_customers', 'brake_freight',
                      algorithms := ['proportional', 'priority_fill', 'lp'])
GROUP BY model_id ORDER BY model_id;
```

`lp` ships everything for 4,222; pro-rata ships everything too but for
9,807.09, and `priority_fill` leaves the last customer at zero. Fairness has a
price, and `fair_share` finds its cheapest form:

```sql
SELECT model_id, metric, round(value, 4) AS value
FROM opt_transport_objectives_by('brake_plants', 'brake_customers', 'brake_freight',
                                 objective := 'fair_share', algorithms := ['proportional', 'lp'])
WHERE metric IN ('total_cost', 'min_fill') ORDER BY model_id, metric;
```

Both give every customer 80%; `lp` does it for 5,075.60 of freight against
pro-rata's 9,807.09.
Customers who refuse split deliveries:

```sql
SELECT model_id, metric, value
FROM opt_transport_objectives_by('brake_plants', 'brake_customers', 'brake_freight',
                                 single_source := true, algorithms := ['lp', 'mip'])
WHERE metric IN ('total_cost', 'proven_optimal') ORDER BY model_id, metric;
```

`lp` is refused (NULL cost, not proven); `mip` single-sources for 5,722, 1,500
more than splitting. And the shadow prices, from the scalar:

```sql
WITH i AS (
  SELECT (SELECT list(qty ORDER BY source) FROM brake_plants) AS s,
         (SELECT list(qty ORDER BY sink) FROM brake_customers) AS d,
         (SELECT list(priority ORDER BY sink) FROM brake_customers) AS pr,
         (SELECT list(p.i ORDER BY p.i, c.j) FROM brake_freight f
            JOIN (SELECT source, row_number() OVER (ORDER BY source) AS i FROM brake_plants) p USING (source)
            JOIN (SELECT sink, row_number() OVER (ORDER BY sink) AS j FROM brake_customers) c USING (sink)) AS ls,
         (SELECT list(c.j ORDER BY p.i, c.j) FROM brake_freight f
            JOIN (SELECT source, row_number() OVER (ORDER BY source) AS i FROM brake_plants) p USING (source)
            JOIN (SELECT sink, row_number() OVER (ORDER BY sink) AS j FROM brake_customers) c USING (sink)) AS lk,
         (SELECT list(f.unit_cost ORDER BY p.i, c.j) FROM brake_freight f
            JOIN (SELECT source, row_number() OVER (ORDER BY source) AS i FROM brake_plants) p USING (source)
            JOIN (SELECT sink, row_number() OVER (ORDER BY sink) AS j FROM brake_customers) c USING (sink)) AS lc
)
SELECT opt_transport_lp(s, d, pr, ls, lk, lc, 'min_cost', false).shadow_price AS freight_per_extra_set
FROM i;
```

`[14.0, 5.0, 19.0]`: one more set at Lyon adds 5 to the bill, at Porto 19.

## The `flow` schema (`opt_transport_by`)

One row per lane per algorithm, in source then sink id order:

| Column | Meaning |
|---|---|
| `model_id` | the algorithm |
| `source`, `sink` | the ids from `supply_data` and `demand_data` |
| `flow` | units on the lane (NULL when the algorithm was refused) |
| `unit_cost`, `cost` | the lane's cost per unit, and `flow * unit_cost` |
| `supply` | the source's supply |
| `demand`, `priority`, `unmet`, `fill_rate` | the sink's |
| `shadow_price` | the source's (NULL for the baselines) |
| `status`, `guarantee`, `bound`, `gap` | the algorithm's, repeated on each row |
| `row_order` | 1..n over the whole table |

The inputs: `supply_data(source, qty)`, `demand_data(sink, qty, priority)`,
`lanes_data(source, sink, unit_cost)`, each a table name or a
`'(SELECT …)'` string, ids of any type, one row per source, sink and lane. A
lane naming an unknown source or sink is an error. A sink with no lane has no
row in the long form; its unmet demand is in `opt_transport_objectives_by`
(metrics `bound`, `delivered`, `gap`, `min_fill`, `priority_value`,
`proven_optimal`, `total_cost`, `unmet`). There is no `group_col`: one call is
one instance.

## Checking a plan yourself

The rule every member keeps: what a source ships, summed in lane order with
`list_sum`, is within its supply; what a sink receives is within its demand.

```sql
WITH r AS (SELECT opt_transport_priority_fill([60.0, 40.0], [50.0, 30.0, 40.0], [1.0, 2.0, 1.0],
                                              [1, 1, 2, 2], [1, 2, 2, 3], [4.0, 6.0, 5.0, 3.0],
                                              'min_cost', false) AS p)
SELECT list_sum([p.flow[k] FOR k IN [1, 2]]) <= 60.0 AND list_sum([p.flow[k] FOR k IN [3, 4]]) <= 40.0 AS within_supply,
       p.flow[2] + p.flow[3] <= 30.0 AS within_demand
FROM r;
```

For `min_cost`, optimality has a classical certificate you can compute in SQL:
balance the shortage with a dummy source whose lanes carry the unmet demand at
a large penalty, solve `u_i + v_j = c_ij` on the lanes with flow, and check
every reduced cost `c_ij - u_i - v_j >= 0`. `test/sql/usecase_transport.test`
does exactly that, enumerates all 3^6 single-source assignments, and checks
each shadow price against a re-solve with one more unit.
