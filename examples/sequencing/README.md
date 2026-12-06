# Sequencing Examples

> **Run order with the least total changeover** — colours on a paint line, flavours on a filler, when nothing is due at a particular time.

This folder contains a runnable, self-checking SQL walkthrough of the `opt_sequence_*` family: two
paint lines with eight colours each and **asymmetric** washdown times (light to dark is quick, dark
to light needs a full flush). The optimum of each line is proven in plain SQL by trying all
8! = 40320 run orders, without calling the extension, and `opt_sequence_exact` must meet it.

## Functions

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_sequence_as_given` | Keeps the order given | **Deliberately weak** baseline: 236 minutes on both lines here, against optima of 67 and 59. Good when the input is already sorted well (light to dark: 67 and 59, the optimum on both lines) |
| `opt_sequence_nearest_neighbour` | From the first job, repeatedly jumps to the cheapest unvisited successor | Fast; strands expensive jobs until last and depends on which job comes first (173 on line A from the order book, 146 from white) |
| `opt_sequence_two_opt` | Nearest-neighbour, then reverses any segment whose reversal lowers total setup | Reaches the optimum on line A (67). On an asymmetric matrix a reversal turns every cheap step inside the segment into an expensive one, so on line B it cannot improve nearest-neighbour's 130 (optimum 59) |
| `opt_sequence_exact` | Held-Karp over (jobs run, last job): the proven optimum, one-way setups included | 67 and 59, the brute-force optima. Exponential: above **15 jobs** it returns `guarantee = 'refused'` with every other field NULL |
| `opt_sequence_best_of` | Up to 15 jobs runs `exact`; above, the best of the heuristics | The default; proven here (59 on line B). Past 15 jobs it is only as good as the heuristics, 130 against 59 on a line like B |
| `opt_sequence_by` | Table macro, one row per job in run order (`position`, `item`, `setup`, `cumulative_setup`) | Grouped instances from a table and a `from_id, to_id, value` pairs table; refuses data with a due-date column (see below) |
| `opt_sequence_objectives_by` | Table macro, one row per (member, metric) | Compare members: `total_setup`, `bound`, `gap`, `proven_optimal` |

The setup matrix is n×n, flattened **row-major**: `setup[i*n+j]` is the cost of running job `j`
right after job `i`. The order a member returns is always a permutation; the script re-sums each
order's changeovers in run order (`list_sum` in doubles) and checks the reported total.

**Only `exact` (and `best_of`, which runs it up to 15 jobs) proves its order.** Every result ends
with `guarantee, bound, gap`. For `exact` and `best_of` within the limit, `guarantee` is `'exact'`,
`bound = total_setup` and `gap = 0`. For the heuristics `bound` is a **lower** bound on `total_setup`
from the cheapest entries and exits, ignoring that the changeovers must form one path;
`gap = (total_setup - bound) / max(total_setup, 1)`. A heuristic's `guarantee` is `'exact'` only when
its order meets that bound (the four-colour example below does); otherwise it reads `'heuristic'`,
even for an optimal order: on line A two_opt's 67 is optimal but still shows a gap of 0.052 against a
bound of 63.5. On line B the bound (58) sits 1 below the optimum, so two_opt's gap of 0.55 is real. A
heuristic's gap is only a ceiling on how far you are from optimal. The heuristics run in quadratic
time per improving 2-opt pass with no size refusal; `exact` is O(2ⁿ · n²) and refuses above 15 jobs.

**Due dates belong to `schedule_*`.** `opt_sequence_by` and `opt_sequence_objectives_by` refuse
data with a column named `due`, `due_date` or `deadline` (any case), with an error that names
`schedule_by`:

```text
sequence_by: data has a due-date column 'due_date', and sequence_by ignores due dates: it minimizes
total setup only, so its run order can make every job late. Fix: use schedule_by(...) ... or pass
ignore_due := true to sequence anyway.
```

If the dates really do not matter for this run, pass `ignore_due := true` (last example below). The
guard reads column names only; the scalar members have no columns to look at.

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_sequencing_examples.sql`](synthetic_sequencing_examples.sql) | Two paint lines, brute-force optima 67 and 59; every member on scalars, the effect of presorting, `_by` and `_objectives_by` on both lines, the certificate and the due-date guard, 37 checks | Synthetic, deterministic |

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/sequencing/synthetic_sequencing_examples.sql
```

A row made only of booleans is a check; every column must read `true`.

---

## Usage

### Spread on a four-colour matrix

```sql
-- Jobs in order-book order: sky blue, white, black, cream. Light to dark is cheap.
-- setup[i*4+j] = washdown when job j follows job i (0-based).
SELECT opt_sequence_as_given(m, 4).total_setup          AS as_given,   -- 125, the weak baseline
       opt_sequence_nearest_neighbour(m, 4).total_setup AS nearest_neighbour,
       opt_sequence_best_of(m, 4)."order"               AS best_order, -- white, cream, sky blue, black
       opt_sequence_best_of(m, 4).total_setup           AS best_of,    -- 26
       opt_sequence_best_of(m, 4).guarantee             AS guarantee,  -- 'exact': best_of runs exact up to 15 jobs
       opt_sequence_exact(m, 4).total_setup             AS exact       -- 26, the proven optimum
FROM (SELECT [ 0.0, 40.0, 11.0, 35.0,
               8.0,  0.0, 20.0,  6.0,
              60.0, 70.0,  0.0, 65.0,
               9.0, 30.0, 18.0,  0.0]::DOUBLE[] AS m);
```

### From tables, every member, checked

```sql
CREATE TABLE shift_colours AS
SELECT * FROM (VALUES (1, 'sky blue', 40), (2, 'white', 0), (3, 'black', 100), (4, 'cream', 10))
       AS t(job_id, colour, darkness);
CREATE TABLE shift_washdowns AS
SELECT a.job_id AS from_id, b.job_id AS to_id,
       CASE WHEN b.darkness >= a.darkness THEN 5 + (b.darkness - a.darkness) / 10
            ELSE 20 + (a.darkness - b.darkness) / 2 END::DOUBLE AS value
FROM shift_colours a, shift_colours b WHERE a.job_id <> b.job_id;

-- One row per (member, job) in run order; every job runs exactly once per member.
SELECT model_id, list(item ORDER BY position) AS run_order, max(cumulative_setup) AS washdown_minutes,
       count(DISTINCT item) = 4 AS every_job_once
FROM opt_sequence_by('shift_colours', 'job_id', 'shift_washdowns',
                     algorithms := ['as_given', 'nearest_neighbour', 'two_opt', 'exact', 'best_of'])
GROUP BY model_id ORDER BY washdown_minutes DESC;
```

### Compare members, and sequence data that carries due dates

```sql
SELECT model_id, metric, value
FROM opt_sequence_objectives_by('shift_colours', 'job_id', 'shift_washdowns',
                                algorithms := ['as_given', 'best_of'])
ORDER BY model_id, metric;

-- With a due_date column, opt_sequence_by stops and names schedule_by unless told otherwise:
SELECT position, item, setup
FROM opt_sequence_by('(SELECT job_id, DATE ''2026-12-07'' AS due_date FROM shift_colours)', 'job_id',
                     'shift_washdowns', ignore_due := true)
ORDER BY position;
```
