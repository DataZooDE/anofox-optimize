# Lot Sizing Examples

> **How much of each item to make in each period, against a capacity per resource and period** — the core MRP / S&OP supply decision.

This folder contains a runnable, self-checking SQL walkthrough of the `opt_lotsize_*` family on a
bakery (3 items × 6 days, one oven with a short day 3), a minimum batch size, a bicycle built from
a frame and two wheels (BOM, dependent demand), and two-stage demand scenarios. The family
minimizes setup cost plus holding cost (plus backlog cost, when allowed). Every optimum it relies
on is proven in plain SQL, without calling the extension.

## Functions

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_lotsize_lot_for_lot` | Makes each period's net requirement in that period (rounded to the lot rules), pulls overloads into earlier periods, item by item in BOM order | **Deliberately weak** baseline: sets up in nearly every period. 1050 vs 693 on the bakery (+52%), 840 vs 480 on the bicycle, 504 vs 376 on the scenarios. Can fail (`not_found`) where a plan exists |
| `opt_lotsize_silver_meal_capacitated` | Silver-Meal lots grown while the cost per period falls and the lot fits the capacity left, overloads pulled earlier; items one at a time | Better heuristic (761 / 500 / 444 here) but greedy per item: an early item can take capacity a later one needs; can fail (`not_found`) where a plan exists |
| `opt_lotsize_exact` | Mixed-integer program over the whole plan (HiGHS) | Proven optimum. **Refused above 5000 variables**; at the time limit (`anofox_optimize_time_limit`) the best plan so far with guarantee `feasible` |
| `opt_lotsize_best_of` | Runs exact and both heuristics, returns the cheapest plan | The default; above exact's limit the better heuristic, labelled `heuristic` |
| `opt_lotsize_by` | Table macro producing the `plan` schema: one row per item and period (and scenario) | Demand, items, usage and capacity as tables; `bom_data :=`, `scenario_col :=`, `backlog_cost :=` |
| `opt_lotsize_objectives_by` | Table macro producing `summary` rows | `total_cost`, `setup_cost`, `holding_cost`, `backlog_cost`, `setups`, `bound`, `gap`, `proven_optimal`, `utilization[<resource>,p<period>]` |

**Model.** Lead time 0. A setup costs `setup_cost` once and takes `setup_time` on every resource
the item uses. A lot is a multiple of `lot_multiple`, at least `min_lot`, at most `max_lot`.
Holding is charged on end-of-period stock. A resource fits a period when its load — per item,
usage × production plus the setup time when it sets up, **summed in item order in doubles** — is
within capacity, with no tolerance. Inventory is derived from the plan, so the balance
`inventory = previous + production − demand − dependent_demand` holds by construction (the
example rechecks it). Without `backlog_cost`, unmet demand is `status = 'infeasible'` with
`violated` naming the capacity row (`capacity[oven,p3]`).

**Scenarios.** With more than one demand scenario this is a two-stage sample average
approximation: production and setups are shared, inventory and backlog are per scenario, the cost
is the mean. `exact`'s plan is **optimal for the sample of scenarios given**, not for the
distribution they were drawn from. The heuristics plan to the largest cumulative demand of any
scenario.

**Certificate.** Every result ends with `guarantee, bound, gap`. Lot sizing minimizes, so `bound`
is a **lower** bound: the proven optimum for `exact` (`gap = 0`, `total_cost = bound`), the LP
relaxation for a heuristic — which is weak for setups (271.6 against an optimum of 693 on the
bakery), so a heuristic's wide gap overstates how far it is off.

**`capacity_dual`** is the cost saved by one more unit of capacity in the LP **with the setups
(and lot counts) fixed at the plan** — a sensitivity of that LP, not of the integer problem. With
`lot_multiple` the lot counts are fixed too, so the item's production cannot move: the dual is
**NULL** in every period of a resource such an item uses (a 0 would read as free capacity). On the
tray-based bakery every oven dual is NULL; without trays the example shows a dual of 1.0 on day 4
and checks it against a re-solve with one more minute.

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_lotsize_examples.sql`](synthetic_lotsize_examples.sql) | Bakery (DP-proven optimum 693), min_lot (625 plans enumerated), bicycle BOM (enumerated 480), SAA scenarios (enumerated 376); every member, `_by`, `_objectives_by`, certificate, utilization and capacity dual, infeasible + backlog; 59 checks | Synthetic, deterministic |

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/lotsize/synthetic_lotsize_examples.sql
```

A row made only of booleans is a check; every column must read `true`.

---

## Usage

### Plan the bakery and compare members

```sql
-- 3 items x 6 days, one oven that runs 60 minutes on day 3; the proven optimum is 693.
SELECT model_id, metric, value
FROM opt_lotsize_objectives_by('lot_demand', 'lot_items', 'lot_usage', 'lot_capacity',
                               algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of'])
WHERE metric IN ('total_cost', 'setups', 'proven_optimal', 'utilization[oven,p3]')
ORDER BY model_id, metric;
```

### Check the plan: capacity per day and the inventory balance

```sql
-- Oven load per day: loaves + setup minutes, summed in item order with list_sum.
WITH plan AS (SELECT * FROM opt_lotsize_by('lot_demand', 'lot_items', 'lot_usage', 'lot_capacity',
                                           algorithms := ['lot_for_lot', 'best_of']))
SELECT
  (SELECT bool_and(load <= available) FROM (
     SELECT p.model_id, p.period,
            list_sum(list(u.time_per_unit * p.production + CASE WHEN p.setup THEN i.setup_time ELSE 0 END
                          ORDER BY p.item)) AS load, any_value(c.available) AS available
     FROM plan p JOIN lot_items i USING (item) JOIN lot_usage u USING (item)
     JOIN lot_capacity c ON c.resource = u.resource AND c.period = p.period GROUP BY ALL)) AS oven_fits,
  (SELECT bool_and(inventory = coalesce(prev, 0) + production - demand) FROM (
     SELECT *, lag(inventory) OVER (PARTITION BY model_id, item ORDER BY period) AS prev FROM plan)) AS balance_holds;
```

### The scalar form and its capacity dual

```sql
-- 30 due in period 2, which makes only 20: the dual of period 2 is 1 (one unit held one period less).
SELECT r.total_cost, r.production, r.utilization, r.capacity_dual, r.guarantee
FROM (SELECT opt_lotsize_exact([[[0.0, 30.0]]],
        [{'holding_cost': 1.0, 'setup_cost': 10.0, 'setup_time': NULL, 'min_lot': NULL, 'max_lot': NULL,
          'lot_multiple': NULL, 'initial_inventory': NULL, 'backlog_cost': NULL}],
        [[1.0]], [[100.0, 20.0]], []) AS r);
```
