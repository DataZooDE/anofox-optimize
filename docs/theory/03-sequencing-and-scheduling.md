# Sequencing and Scheduling

> Both order jobs. One minimises changeover, the other hits deadlines. Mixing
> them up produces an efficient schedule that misses every due date.

## Sequencing (`sequence_*`)

**Problem.** Given a matrix of changeover costs between jobs, find the order
minimising total changeover. This is the travelling salesman problem in
disguise — jobs are cities, changeovers are distances — as an open path (any
job first, no return), and usually an ASYMMETRIC one: light-to-dark is a
quick rinse, dark-to-light a full flush.

**Hardness.** NP-hard.

### The members

**`as_given`** — the input order, unchanged. Your incumbent policy, and the
number every improvement should be measured against.

**`nearest_neighbour`** — repeatedly jump to the cheapest unvisited job.
Fast, and characteristically leaves one expensive edge at the end when the
only remaining job is far from everything.

**`two_opt`** — start from nearest neighbour, then repeatedly reverse a
segment when doing so shortens the path. The standard local improvement for
symmetric costs; removes the crossing edges that nearest neighbour produces.
With one-way setups it is blind: a reversal runs every setup inside the
segment backwards, so most moves pay the expensive direction and it often
stops where nearest neighbour left it.

**`exact`** — Held-Karp dynamic programming over (set of jobs run, last job):
the proven optimum, for symmetric and one-way setups alike. Without a clock
one cost per state is enough (contrast `schedule_exact` below). Exponential:
above 15 jobs it returns `guarantee = 'refused'` with every other field NULL.

**`best_of`** — `exact` up to 15 jobs (proven, `guarantee = 'exact'`); above
that the best of `two_opt`, `nearest_neighbour` and `as_given`. On one-way
setups that best heuristic was measured at 1.34x to 2.2x the optimum in 13 of
36 asymmetric variants, so past 15 jobs treat its answer as a heuristic.

## Scheduling (`schedule_*`)

**Problem.** One machine, jobs with processing times, due dates and
priorities, plus a **sequence-dependent setup** between consecutive jobs.
Minimise total priority-weighted tardiness, `Σ wⱼ · max(0, Cⱼ − dⱼ)`.

In the standard notation: `1 | s_ij | Σ wⱼTⱼ`.

**Hardness.** NP-hard even without setups. With them, the completion time of
every job depends on the whole preceding order.

### The setup matrix and the virtual start

Setups are `(n+1) × (n+1)`, row-major, with index 0 as a **virtual start**:
`setup[i*(n+1)+j]` is the cost of running job `j-1` after job `i-1`, and row 0
is the cost of running a job first. The virtual start matters — the first
job's setup is real machine time, and ignoring it changes every completion
time downstream.

### The members

**`edd`** — earliest due date. Optimal for *maximum lateness* with no setups,
and the textbook default. It ignores priorities and setups entirely, which
makes it arbitrarily bad here: on the test-suite instance it pays **617**
against an optimum of **60**.

**`wspt`** — weighted shortest processing time, ordering by `wⱼ/pⱼ`. Optimal
for weighted *completion* time with no due dates. Ignores due dates and
setups.

**`atcs`** — Apparent Tardiness Cost with Setups. At each step, pick the job
maximising

```
(wⱼ/pⱼ) · exp(−slackⱼ / k₁·p̄) · exp(−setupⱼ / k₂·s̄)
```

Three pressures at once: value density, urgency, and cheapness of the
changeover. The exponential terms decay the contribution of jobs that are not
yet urgent or expensive to switch to. This is the strongest constructive rule
in the family.

**`local_search`** — ATCS, then improvement moves: swap any pair, and
**relocate** a job to any other position.

> Relocation is not optional, and this was learned the hard way. An earlier
> version tried only *adjacent* swaps and returned **168** against a proven
> optimum of **60** — worse than plain hand-written SQL for the same problem.
> Under sequence-dependent setups, moving a single job next to a cheap
> predecessor can save more than any number of neighbour exchanges. With
> relocation added it reaches 60.

**`exact`** — the proven optimum, for at most 14 jobs.

**`best_of`** — `local_search`, `atcs`, `edd` and `wspt`, **not** `exact`:
best_of must stay usable at any size, so it never goes exponential. It can
therefore lose to `exact` (55 against 47 on a 5-job instance in
`test/sql/scheduling.test`); ask for `exact` by name when the instance is small.

**The heuristics' bound.** Every member reports a lower bound on weighted
tardiness. With at most 10 jobs it is the proven optimum: the member runs
`exact`'s dynamic program to certify its own order (it still returns that
order), about 2 ms per call at 10 jobs against hundredths of a millisecond for
the dispatch rules, which is why the cut-off is 10 and not 14 (about 110 ms at
14). So on those sizes `gap` is the true distance to the optimum, and a
heuristic order that meets it is reported `'exact'` (local_search on P6). Above
10 jobs the bound is a relaxation: each job finishes no earlier than its
cheapest incoming setup plus its processing time, and the last job no earlier
than the sum of those. It ignores how setups delay later jobs, so it is often
0 (it is on P6) and every gap then reads 1.

### Why the exact solver needs a Pareto frontier

The natural approach is Held-Karp: a state per (set of scheduled jobs, last
job), keeping the cheapest way to reach it. **That is wrong here**, and
subtly so.

With sequence-dependent setups, the elapsed clock at a state depends on the
*path* taken, not just on which jobs are done. So two ways of reaching the
same (set, last) can differ in both cost and time — and a costlier prefix
that finishes *earlier* may beat a cheaper one on everything that follows,
because every later job becomes less tardy.

Keeping only the cheapest label discards that branch. The first
implementation did exactly this and returned **91** on an instance where the
local search returned **60** — an "exact" solver losing to a heuristic, which
is how the bug was found.

The fix is to keep a **Pareto frontier** of `(time, cost)` labels per state.
A label dominates another when it is *neither later nor dearer*; anything
dominated can be discarded because nothing reachable from it is better. What
survives is every trade-off that could still win. With the frontier, the
solver returns 60, matching an independent computation.

The cost is that the state space is no longer bounded by `2ⁿ · n` but by the
frontier sizes, which is why the limit is 14 jobs rather than 20. The
function refuses beyond that: `guarantee = 'refused'`, every other field
NULL, so a query over many groups still answers the ones within the limit.

## Which to reach for

| Situation | Function |
|---|---|
| Changeovers dominate, no meaningful due dates | `sequence_best_of` (proven up to 15 jobs) |
| ≤ 15 jobs, changeovers only, and you want to call the proof by name | `sequence_exact` |
| Due dates matter | `schedule_best_of` |
| ≤ 14 jobs and you want the proven optimum | `schedule_exact` |
| You need to show what the current policy costs | `sequence_as_given`, `schedule_edd` |
| Large instance, tardiness matters | `schedule_local_search` |
