# Working With Your Tables

> Getting data in and answers out, without silently scrambling the order.

**Use this guide to:**
- Aggregate rows into the list arguments these functions take
- Build matrices from `(from, to, value)` triples
- Join results back onto your rows
- Run an optimization per group

These functions are scalar functions over lists. Everything here is about the
boundary between your rows and those lists — which is where the mistakes are.

## The ordering rule

**Aggregate with an explicit `ORDER BY`, and read results back with the same
order.** The functions return positional results; they have no idea what your
primary key is.

```sql
-- GOOD: one explicit ordering used on the way in and on the way out
WITH ordered AS (
    SELECT item_id, size, row_number() OVER (ORDER BY item_id) AS pos
    FROM items
),
packed AS (
    SELECT opt_pack_best_of(list(size ORDER BY pos), 1000.0).assignment AS bins
    FROM ordered
)
SELECT o.item_id, p.bins[o.pos] AS bin_number
FROM ordered o CROSS JOIN packed p;
```

```sql
-- BAD: row_number() with no ORDER BY is not stable, and list() with no
-- ORDER BY need not match it. This can silently assign the wrong bins.
SELECT opt_pack_best_of(list(size), 1000.0) FROM items;
```

Remember: **everything is 1-based, as in SQL.** Lists are 1-indexed, and so
are the returned bins and orders: present them as they are, and
`items[order[k]]` is the *k*-th item to run. (Before v2026.10.26 bins and
orders were 0-based.)

## Building a matrix from triples

Four families take a matrix flattened row-major: `sequence_*`, `schedule_*`,
`assortment_*`, `portfolio_*`. Your tables almost certainly store it as
triples instead.

```sql
-- setup_costs(from_job, to_job, cost), job ids 1..n
SELECT opt_matrix_from_triples(
         list(from_job), list(to_job), list(cost),
         (SELECT count(*) FROM jobs),   -- n
         1                              -- ids are 1-based
       ) AS setup_matrix
FROM setup_costs;
```

- Cells you do not supply are **0**.
- Supplying the same cell twice **raises** rather than keeping whichever
  arrived last — silent last-write-wins is how a matrix quietly stops
  matching the table it came from.
- An out-of-range id raises an error naming `n` and `index_base`, so you can
  see which of the two is wrong.

### The scheduling matrix is (n+1) × (n+1)

`schedule_*` needs a **virtual start** at index 0: `setup[i*(n+1)+j]` is the
cost of running job `j-1` after job `i-1`, and row 0 is the cost of running a
job first. Build it with `n+1` and shift your ids up by one:

```sql
-- schedule_setups(from_job, to_job, cost): job ids 1..n, from_job 0 = before the first job
SELECT opt_matrix_from_triples(
         list(from_job),      -- 0 means "from the virtual start"
         list(to_job),
         list(cost),
         (SELECT count(*) FROM jobs) + 1,
         0
       ) AS setup_matrix
FROM schedule_setups;
```

## Optimizing per group

Because these are scalar functions over aggregates, "one optimization per
warehouse" is a plain `GROUP BY`:

```sql
WITH ordered AS (
    SELECT warehouse_id, item_id, size,
           row_number() OVER (PARTITION BY warehouse_id ORDER BY item_id) AS pos
    FROM items
),
packed AS (
    SELECT warehouse_id,
           opt_pack_best_of(list(size ORDER BY pos), 1000.0) AS r
    FROM ordered
    GROUP BY warehouse_id
)
SELECT o.warehouse_id, o.item_id, p.r.assignment[o.pos] AS bin_number
FROM ordered o
JOIN packed p USING (warehouse_id);
```

Each group is solved independently, and DuckDB parallelises the groups.

The `_by` long forms take `group_col :=` and do the same, with two rules to
know:

- **A pair table is per group if it has the group column, shared if not.**
  A setup, substitution or covariance table (`setup_data`,
  `substitution_data`, `covariance_data`) that has a column with the same
  name as `group_col` (matched case-insensitively) is matched by
  **(group, id)**: the row `('A', 1, 2, 1.0)` applies to items 1 and 2 on
  line A only, so lines that reuse ids 1..n can each have their own setups.
  A pair may then repeat across groups but not within one. A pair table
  **without** that column is shared: the row `(1, 2, 1.0)` applies to items
  1 and 2 in *every* group that contains them, and a repeated pair is an
  error. Without `group_col` a column of that name is just another column
  and is ignored.
- **Scalar parameters apply to every group.** A capacity, shelf size,
  `max_holdings` or `weight_cap` is one value for all groups; a different
  limit per group needs one call per group.

```sql
CREATE TABLE line_jobs AS
    SELECT * FROM (VALUES ('A', 1), ('A', 2), ('A', 3), ('B', 1), ('B', 2), ('B', 3)) t(line, job);
-- one-way setups: on line A 1 -> 2 -> 3 is cheap, on line B 3 -> 2 -> 1 is
CREATE TABLE line_setup AS
    SELECT * FROM (VALUES ('A', 1, 2, 1.0), ('A', 2, 3, 1.0), ('A', 1, 3, 9.0),
                          ('A', 3, 1, 9.0), ('A', 2, 1, 9.0), ('A', 3, 2, 9.0),
                          ('B', 3, 2, 1.0), ('B', 2, 1, 1.0), ('B', 3, 1, 9.0),
                          ('B', 1, 3, 9.0), ('B', 1, 2, 9.0), ('B', 2, 3, 9.0)) t(line, from_id, to_id, value);
-- the setup table has a line column: each line gets its own order, A 1, 2, 3 and B 3, 2, 1
SELECT line, list(item ORDER BY position) AS job_order
FROM opt_sequence_by('line_jobs', 'job', 'line_setup', group_col := 'line')
GROUP BY line ORDER BY line;

-- the same setups without the line column (line A's here) are shared: both lines get 1, 2, 3
SELECT line, list(item ORDER BY position) AS job_order
FROM opt_sequence_by('line_jobs', 'job', '(SELECT from_id, to_id, value FROM line_setup WHERE line = ''A'')',
                     group_col := 'line')
GROUP BY line ORDER BY line;
```

## Families that read several tables

The planning families take their inputs the way an ERP stores them, as
separate tables, and their `_by` macros take the **table names**:

| family | tables | guide |
|---|---|---|
| `opt_lotsize_by` | demand `(item, period, qty)`, items `(item, holding_cost, setup_cost, …)`, usage `(item, resource, time_per_unit)`, capacity `(resource, period, available)`; optional `bom_data :=` `(parent_material_id, child_material_id, quantity_per)` | [lot sizing](families/lotsize.md) |
| `opt_transport_by` | supply `(source, qty)`, demand `(sink, qty, priority)`, lanes `(source, sink, unit_cost)` | [supply allocation](families/transport.md) |
| `opt_mckp_by` | one table, one row per option, with one cost column per budget | [multiple-choice knapsack](families/mckp.md) |
| `opt_knapsack_md_by`, `opt_pack_vector_by` | one row per item **and** dimension, plus the capacities | [multi-dimensional](families/multidim.md) |

Three rules hold for all of them:

- **The macro does the ordering.** Rows are sorted by their keys (item and
  period, source and sink, unit and option) before they become lists, so you
  never build the lists yourself, and the long form comes back in that order
  (`row_order`).
- **Missing is not zero, except where the guide says so.** A missing demand
  row is 0; a resource missing a period in `capacity_data` is an **error**, not
  an idle machine, because a silent 0 would make every plan infeasible for the
  wrong reason. A lane that is not in the lanes table does not exist.
- **Keys must join.** An item in the demand with no row in the items table,
  or a lane naming an unknown plant, raises an error naming the key.

A bakery plan, straight from four tables:

```sql
SELECT item, period, demand, production, inventory
FROM opt_lotsize_by('lot_demand', 'lot_items', 'lot_usage', 'lot_capacity')
WHERE item = 'bread' ORDER BY row_order;
```

The long form is a table like any other, so checking it against your own
tables is a join. Here the oven's load per day, recomputed from the plan and
`lot_usage`, set-up time included:

```sql
WITH plan AS (
    SELECT item, period, production, setup
    FROM opt_lotsize_by('lot_demand', 'lot_items', 'lot_usage', 'lot_capacity')
)
SELECT c.period, c.available,
       list_sum(list(p.production * u.time_per_unit + CASE WHEN p.setup THEN i.setup_time ELSE 0 END
                     ORDER BY p.item)) AS load
FROM plan p
JOIN lot_usage u USING (item)
JOIN lot_items i USING (item)
JOIN lot_capacity c ON c.resource = u.resource AND c.period = p.period
GROUP BY c.period, c.available
ORDER BY c.period;
```

## Unpacking a struct result

Every function returns a struct. Pull fields with dot notation, and unnest
list fields when you want rows:

```sql
WITH r AS (SELECT opt_knapsack_best_of(list(value), list(weight), 1000.0) AS k FROM shipments)
SELECT k.total_value, k.total_weight FROM r;

-- as rows, aligned with the input order
WITH ordered AS (
    SELECT shipment_id, value, weight,
           row_number() OVER (ORDER BY shipment_id) AS pos
    FROM shipments
),
r AS (
    SELECT opt_knapsack_best_of(list(value ORDER BY pos), list(weight ORDER BY pos), 1000.0).selected AS sel
    FROM ordered
)
SELECT o.shipment_id, r.sel[o.pos] AS take_it
FROM ordered o CROSS JOIN r;
```

Field names that collide with SQL keywords are quoted: `schedule_*` and
`sequence_*` return `"order"`.

```sql
SELECT opt_schedule_best_of(p, d, w, s, n)."order" FROM jobs_input;
```

## Types

Inputs are `DOUBLE[]`; cast integer columns on the way in:

```text
list(CAST(size AS DOUBLE) ORDER BY pos)
```

Counts and cardinality limits are `BIGINT`. Passing an integer column
directly is fine.
