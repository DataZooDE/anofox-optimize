# Scheduling Examples

> **Run order on one machine against due dates** — changeovers that depend on both jobs, customers that matter more than others.

This folder contains a runnable, self-checking SQL walkthrough of the `opt_schedule_*` family on two
machines of a contract-packing plant: M1 is pilot P6 (10 jobs, asymmetric changeovers), M2 a 5-job
queue on which `best_of` loses to `exact`. The objective is **priority-weighted tardiness**,
`sum(priority * max(0, finish - due))`. Both optima (60 and 47) are proven in plain SQL by a
label-setting dynamic program, without calling the extension.

## Functions

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_schedule_edd` | Earliest due date first | **The textbook rule, weak here**: ignores priorities and changeovers. 617 on M1 against an optimum of 60, with 8 of 10 jobs late |
| `opt_schedule_wspt` | Highest priority per minute of run time first | Strong when nearly everything is late; ignores due dates and changeovers. 291 on M1 |
| `opt_schedule_atcs` | Apparent tardiness cost with setups: weighs priority, slack and changeover together | A dispatch rule for this objective; 168 on M1, 87 on M2 |
| `opt_schedule_local_search` | ATCS, then swaps any two jobs and relocates one job while that helps | Usually the best heuristic (60 on M1, the optimum), but a local optimum: 55 on M2 against 47 |
| `opt_schedule_exact` | Held-Karp dynamic program over (finished set, last job), keeping every undominated clock | The proven optimum. Exponential: **refuses more than 14 jobs**: guarantee `'refused'`, every other field NULL; use the heuristics there |
| `opt_schedule_best_of` | Runs the four heuristics, returns the lowest weighted tardiness | Usable at any size, **does not use `exact`'s order, and can lose to it** (55 vs 47 on M2; its bound shows 47 and its gap 8/55). With at most 14 jobs, run `exact` too |
| `opt_schedule_by` | Table macro, a Gantt chart: one row per job with `start`, `end`, `setup`, `tardiness`, `status` | Grouped machines from a job table and a `from_id, to_id, value` changeover table (`from_id` NULL = before the first job) |
| `opt_schedule_objectives_by` | Table macro, one row per (member, metric) | Compare members: `total_weighted_tardiness`, `makespan`, `late_jobs`, `bound`, `gap`, `proven_optimal` |

The setup matrix is (n+1)×(n+1), flattened **row-major**; index 0 is the idle machine, so
`setup[i*(n+1)+j]` is the changeover before job `j` when job `i` ran last, and row 0 is the changeover
before the first job. A job's changeover runs right before it, so the last `end` is the makespan.
The script recomputes every member's tardiness and makespan from its order and the inputs.

**Certificate.** Every result ends with `guarantee, bound, gap` on weighted tardiness. `exact` reports
`'exact'`, `bound` = its tardiness and `gap = 0`. For the heuristics `bound` is a **lower** bound.
With at most 10 jobs it is the proven optimum: every member runs `exact`'s dynamic program to
certify its own order (about 2 ms per call at 10 jobs, much more than EDD itself), so on both machines
here the bound is 60 and 47, local_search's 60 on M1 is reported `'exact'`, and best_of's 55 on M2
shows its true gap 8/55. Above 10 jobs the bound is a relaxation in which each job finishes no earlier
than its cheapest changeover plus its run time; it ignores how jobs delay each other (it would be 0 on
both machines here, every gap 1), so there a large gap does not mean a poor order; compare against
`exact` on an instance of at most 14 jobs instead.

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_scheduling_examples.sql`](synthetic_scheduling_examples.sql) | Two machines (P6 and a 5-job queue), DP-proven optima 60 and 47; every member on scalars, the Gantt chart from `_by`, `_objectives_by`, the certificate, 35 checks | Synthetic, deterministic (P6 from `test/sql/pilot_scenarios.test`) |

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/scheduling/synthetic_scheduling_examples.sql
```

A row made only of booleans is a check; every column must read `true`.

---

## Usage

### Spread on P6, and what the optimum is

```sql
-- p6: 10 jobs, run times, due times, priorities and the 11x11 changeover matrix.
SELECT opt_schedule_edd(proc, due, prio, setup, n).total_weighted_tardiness          AS edd,   -- 617
       opt_schedule_atcs(proc, due, prio, setup, n).total_weighted_tardiness         AS atcs,
       opt_schedule_best_of(proc, due, prio, setup, n).total_weighted_tardiness      AS best_of,
       opt_schedule_exact(proc, due, prio, setup, n).total_weighted_tardiness        AS optimum, -- 60
       opt_schedule_exact(proc, due, prio, setup, n).guarantee                       AS guarantee
FROM p6;
```

### A Gantt chart from tables

```sql
-- jobs(job, minutes, due, priority); changeovers(from_id, to_id, value), from_id NULL = first job.
SELECT position, task AS job, start, "end", setup, due, tardiness, status
FROM opt_schedule_by('jobs', 'job', 'minutes', 'due', 'priority',
                     setup_data := 'changeovers', algorithms := ['exact'])
ORDER BY position;
```

### Compare members and read the certificate

```sql
SELECT model_id, metric, value
FROM opt_schedule_objectives_by('jobs', 'job', 'minutes', 'due', 'priority', setup_data := 'changeovers',
                                algorithms := ['edd', 'local_search', 'exact', 'best_of'])
WHERE metric IN ('total_weighted_tardiness', 'late_jobs', 'bound', 'gap', 'proven_optimal')
ORDER BY model_id, metric;
```
