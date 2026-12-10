# anofox-optimize

[![Main Extension Distribution Pipeline](https://github.com/DataZooDE/anofox-optimize/actions/workflows/MainDistributionPipeline.yml/badge.svg)](https://github.com/DataZooDE/anofox-optimize/actions/workflows/MainDistributionPipeline.yml)
[![DuckDB](https://img.shields.io/badge/DuckDB-v1.5.6%20%7C%20v2.0.1-blue)](https://duckdb.org)
[![License](https://img.shields.io/badge/license-BSL%201.1-green)](LICENSE)
[![Claude Code](https://img.shields.io/badge/Claude_Code-AI_skills_plugin-D97757)](#claude-code-skills)

**Combinatorial decision algorithms as DuckDB functions.** Pack containers,
choose an assortment, sequence a machine, allocate a portfolio — in SQL,
plan lot sizes against capacity, allocate scarce supply — in SQL, against the
tables the data already lives in. No solver process, no external service, no
modelling language: the LP/MIP solver ([HiGHS](https://highs.dev)) behind the
fixed problem templates is compiled into the extension, DuckDB-Wasm included.

> **Built for AI pair-programming.** anofox-optimize ships an installable
> **Claude Code plugin**: five skills that take an assistant from a business
> problem to the right family, the right table shape, a solved and checked
> decision, and a chart. Install with
> `/plugin marketplace add DataZooDE/anofox-optimize` →
> `/plugin install anofox-optimize@anofox-optimize`.
> See [Claude Code skills](#claude-code-skills).

```sql
INSTALL anofox_optimize FROM community;
LOAD anofox_optimize;

-- Fit cartons into the fewest 1000-unit containers
SELECT opt_pack_best_of(list(size ORDER BY carton_id), 1000.0).bins_used
FROM cartons;
```

## What it does

Thirteen families, each solving one decision shape. Every member of a family
shares an identical signature, so swapping one identifier swaps the algorithm
and nothing else.

| Family | Decision | Example function |
|---|---|---|
| `pack_*` | fit items into fewest containers | `opt_pack_best_of` |
| `knapsack_*` | pick a subset under one capacity | `opt_knapsack_best_of` |
| `wave_*` | group orders into capacity-limited waves | `opt_wave_best_of` |
| `sequence_*` | order jobs to cut changeover cost (proven up to 15 jobs) | `opt_sequence_best_of` |
| `schedule_*` | order jobs against due dates with setups | `opt_schedule_best_of` |
| `assortment_*` | choose what to stock when products interact | `opt_assortment_best_of` |
| `portfolio_*` | choose assets and weights under a holding limit | `opt_portfolio_best_of` |
| `mckp_*` | one option per unit under shared budgets | `opt_mckp_best_of` |
| `lotsize_*` | production quantities per item and period under capacity, with setups, BOM, demand scenarios | `opt_lotsize_best_of` |
| `transport_*` | allocate scarce supply to customers over lanes | `opt_transport_best_of` |
| `knapsack_md_*` | pick a subset under several capacities at once | `opt_knapsack_md_best_of` |
| `pack_vector_*` | fit items into fewest containers, several capacities each | `opt_pack_vector_best_of` |
| `matrix_from_triples` | build a matrix from `(from, to, value)` rows | — |

Every function has a short `opt_` alias: `anofox_optimize_pack_best_of` and
`opt_pack_best_of` are the same function.

Every index a function returns (a bin, a wave, a position in an order) is a
1-based BIGINT, as in SQL: `items[result.order[k]]` is the *k*-th item.

`opt_*_best_of` runs every algorithm in its family and returns the winner
(scheduling's leaves out the exponential `schedule_exact`; sequencing's runs
`sequence_exact` up to 15 jobs and its heuristics above).
Start there.

## A real example

Choosing which shipments go on a cheaper but capacity-limited carrier is
exactly subset-sum. On a 60-shipment instance where a perfect 1000-unit fill
exists, greedy rules top out at 968 — `best_of`'s dynamic program finds the
perfect fill:

```sql
SELECT opt_knapsack_best_of(
         list(weight ORDER BY shipment_id),   -- value == weight: savings scale with weight
         list(weight ORDER BY shipment_id),
         1000.0
       ).total_weight AS loaded_on_cheap_carrier
FROM shipments;
-- 1000.0
```

## Honesty about guarantees

Every answer says what it proves. Each scalar result STRUCT ends with three
fields, and every `_by` long form carries them as columns right before
`row_order`:

- **`guarantee`**: `'exact'` (proven optimal, gap 0), `'feasible'` (a valid
  solver plan without an optimality proof: the solver stopped at its time or
  gap limit, the plan was repaired after the solver (`mckp_exact`), or the plan
  does not meet the solver's own bound; bound and gap when the solver has one,
  which `transport_*` does not), `'heuristic'` (valid, optimality not proven)
  or `'refused'` (outside the member's documented limits: too large, or a
  feature it does not support, such as `transport_lp` with `single_source`,
  or, for the LP/MIP members, a solve that stopped before it had any plan;
  every other field is NULL);
- **`bound`**: a proven bound on the family's primary objective, which each
  description names (a lower bound when minimizing, an upper bound when
  maximizing), NULL when none is known;
- **`gap`**: `|objective - bound| / max(|objective|, 1)`, NULL without a bound.
  `'exact'` is decided by a purely relative comparison of objective and bound,
  not by `gap`: on an instance whose values are all far below 1, a tiny gap
  can still be a real one, and the answer is not called optimal.

`schedule_exact` returns a **proven optimum** and refuses (guarantee
`'refused'`, every other field NULL) more than 14 jobs. `knapsack_best_of` (also callable as `knapsack_exact`, an alias) is
`'exact'` only when its dynamic program ran, inside a cell and memory limit,
on weights with at most six decimals and its answer fit in doubles as it was (a
selection fits when its weights, summed in doubles, are within capacity, so
0.1 + 0.2 does not fit 0.3). Past the limits it returns its best greedy
answer labelled `'heuristic'`, with the Dantzig (LP) bound; see
[docs/theory/02](docs/theory/02-packing-and-knapsack.md#knapsack-knapsack_).
The heuristic members carry bounds: the L1 bound for packing, the fractional
relaxation for waves, cheapest-setup bounds for sequencing, Dantzig for
knapsack, and for scheduling the proven optimum up to 10 jobs (unless the
dynamic program's label budget runs out) and a relaxation above. A member that
meets its bound is reported `'exact'`. Those bounds are weak on hard
instances, so a large gap may be the bound's fault rather than the answer's.
Assortment and portfolio compute no bound: always `'heuristic'`, bound NULL.

`mckp_*`, `lotsize_*`, `transport_*` and the `exact` members of `knapsack_md_*`
and `pack_vector_*` solve a fixed LP/MIP model with HiGHS. Users never write
constraints; when the model is infeasible the result says so
(`status = 'infeasible'`, no plan) and names the constraint group that cannot
be met, such as `'budget[1]'`, or `'capacity[r1,p3]'` from the scalar
`lotsize_*` and `'capacity[oven,p3]'` from `lotsize_by`, which uses your
resource names. Two settings control
the solver: `SET anofox_optimize_time_limit = 10` (seconds; 5 on DuckDB-Wasm)
and `SET anofox_optimize_mip_gap = 0`. An answer cut off by the time limit is
`'feasible'` and may differ between machines.

Each family also ships a deliberately **weak** member (`pack_next_fit`,
`portfolio_top_return`, `assortment_top_margin`, `sequence_as_given`). You
need an honest baseline to know whether optimizing bought you anything, and
"what we do today" is usually a greedy rule.

Functions that would blow up refuse rather than hang: `schedule_exact` answers
`guarantee = 'refused'` (every other field NULL) above 14 jobs, and
`schedule_best_of` or `schedule_local_search` handle any size.

## Two ways to pick the wrong function, and the guards against them

Both used to return a confident answer to the wrong question. Now each one
asks you to say what you mean:

- **Assortment economics.** The same shelf data can be scored two opposite
  ways — listed products cannibalizing each other, or the demand of delisted
  products moving to the survivors — and optimizing the wrong one is worse than
  not optimizing at all. `assortment_*` therefore takes a required
  `demand_on_delist`: `'cannibalize'` or `'recapture'`, as the fifth argument of
  every member and as `demand_on_delist :=` in `assortment_by`. There is no
  default; the value is echoed in the result. (The former
  `assortment_recapture_*` family is now `demand_on_delist := 'recapture'`.)
- **`sequence_*` vs `schedule_*`** both order jobs, but only `schedule_*`
  knows about due dates. `sequence_by` refuses data with a `due`, `due_date`
  or `deadline` column and points to `schedule_by`; `ignore_due := true`
  overrides.

See [Choosing a Family](docs/guides/02-choosing-a-family.md).

## Plot the decisions

`pack_by`, `wave_by` and `schedule_by` run the solvers over your rows and return
one row per item or job, in the long tables
[anofox-visualization](https://github.com/DataZooDE/anofox-visualization) plots
with no reshaping. Pass several algorithms to compare them: each one becomes a
`model_id`.

```sql
INSTALL anofox_visualization FROM community;
LOAD anofox_optimize; LOAD anofox_visualization;

-- Containers filled carton by carton, next fit against bin completion.
SELECT anofox_plot(t) FROM opt_pack_by('cartons', 'carton_id', 'size', 1000.0,
    algorithms := ['next_fit', 'bin_completion']) t;

-- A Gantt chart per algorithm; late jobs in red. Setups come from a
-- (from_id, to_id, value) table, from_id NULL being the first job's.
SELECT anofox_plot(t) FROM opt_schedule_by('jobs', 'job', 'minutes', 'due', 'priority',
    setup_data := 'changeovers', algorithms := ['edd', 'best_of']) t;

-- The objectives side by side (bins_used; late_jobs, makespan, total_weighted_tardiness).
SELECT anofox_plot(t) FROM opt_schedule_objectives_by('jobs', 'job', 'minutes', 'due', 'priority',
    setup_data := 'changeovers', algorithms := ['edd', 'wspt', 'best_of']) t;
```

- **Bins, waves and positions start at 1**, as everywhere in SQL (and in the scalar
  solvers since v2026.10.26).
- **`row_order`** (the last column of every producer) numbers the rows 1..n in the
  producer's own order, so a consumer can keep it: `list(t ORDER BY t.row_order)`.
- **`guarantee`, `bound`, `gap`** come right before it in every long form, the
  solver's certificate for that algorithm; every summary reports them as the
  metrics `bound`, `gap` and `proven_optimal`.
- **`group_col` splits the rows into instances**, e.g. one packing per warehouse.
  In a schedule each group is a machine: one lane of the Gantt chart. The assignment
  plot does not separate groups, so plot packings and waves one group at a time
  (`WHERE site = 'w1'`).
- `knapsack_by` and `assortment_by` plot which items
  were picked (`selection`), `sequence_by` the run order with its cumulative setup
  (`sequence`), and `portfolio_by` the weights (`weights`). Their
  `*_objectives_by` plot as model comparisons.
- **A matrix argument is a pairs table** with the columns `from_id, to_id, value`:
  `setup_data`, `substitution_data` or `covariance_data`. A missing pair is 0;
  a covariance pair given once counts both ways.
- The tables follow the anofox integration contract (`assignment`, `schedule`,
  `selection`, `sequence`, `weights` and `summary`), and `duckdb_functions()` tags
  the producers.
- Plan and details: [docs/ANOFOX_CONTRACT_PLAN.md](docs/ANOFOX_CONTRACT_PLAN.md).

## Claude Code skills

```text
/plugin marketplace add DataZooDE/anofox-optimize
/plugin install anofox-optimize@anofox-optimize
```

The skills follow the work rather than the function list (the list is in
`duckdb_functions()` already) and load on their own when a conversation needs them:

| Skill | Covers |
|---|---|
| `anofox-optimize-formulate` | business problem → family and member; cannibalize vs recapture; sequencing vs scheduling |
| `anofox-optimize-data-prep` | ordered lists, 1-based results, `opt_matrix_from_triples`, the (n+1)² schedule matrix, pairs tables |
| `anofox-optimize-solve` | the `*_by` long forms per group and algorithm, scalar solvers, joining back to rows |
| `anofox-optimize-evaluate` | `*_objectives_by`, feasibility checks, bounds, exact and weak members, tests that can fail |
| `anofox-optimize-visualize` | `anofox_plot` with anofox-visualization, the contract schemas, discovery tags |

They live in [`plugins/anofox-optimize/`](plugins/anofox-optimize/); in a clone, load
them with `claude --plugin-dir ./plugins/anofox-optimize`. `make check-docs` runs
every SQL example in them against the built extension, so a renamed function, a
changed signature or an uncovered new member fails the build.
See [Using With Claude Code](docs/guides/05-using-with-claude-code.md).

## Documentation

**Guides** — how to use it:
[Getting Started](docs/guides/01-getting-started.md) ·
[Choosing a Family](docs/guides/02-choosing-a-family.md) ·
[Working With Your Tables](docs/guides/03-working-with-your-tables.md) ·
[Validating Results](docs/guides/04-validating-results.md) ·
[Using With Claude Code](docs/guides/05-using-with-claude-code.md) ·
family guides for [multiple-choice knapsack](docs/guides/families/mckp.md),
[lot sizing](docs/guides/families/lotsize.md),
[supply allocation](docs/guides/families/transport.md) and
[multi-dimensional](docs/guides/families/multidim.md)

**Examples** — [`examples/`](examples/): one folder per family, a README and a
runnable script that walks a business case and asserts its own results.

**Theory** — how it works behind the curtain:
[How It Works](docs/theory/01-how-it-works.md) ·
[Packing and Knapsack](docs/theory/02-packing-and-knapsack.md) ·
[Sequencing and Scheduling](docs/theory/03-sequencing-and-scheduling.md) ·
[Selection](docs/theory/04-selection.md) ·
[Complexity and Limits](docs/theory/05-complexity-and-limits.md) ·
[LP/MIP Families and the Certificate](docs/theory/06-lp-mip-families.md)

**Reference** — [API_REFERENCE.md](docs/API_REFERENCE.md), generated from
`duckdb_functions()` of the built extension so it cannot drift from the code.

## Building from source

```bash
git clone --recurse-submodules https://github.com/DataZooDE/anofox-optimize
cd anofox-optimize
make release        # or: make debug
make test
```

Pure C++ — no Rust toolchain required. Built against DuckDB v2.0.1 (the submodule, so the local default) and v1.5.6 (CI builds both).

**DuckDB-Wasm:** the community build loads in DuckDB-Wasm v2.0.0
([shell.duckdb.org](https://shell.duckdb.org)). The community's **v1.5.6** wasm
build currently does not load in a v1.5.6 DuckDB-Wasm host, because of a
toolchain mismatch in how it is built
([#28](https://github.com/DataZooDE/anofox-optimize/issues/28)); use v2.0.0
in the browser. Native installs are unaffected.

## Testing

The suite asserts against optima computed **outside** this extension —
Falkenauer triplets whose optimum is fixed by construction, subset-sum solved
by DP, Held-Karp scheduling, and portfolio enumeration over all 15,504
subsets. A test that only checks self-consistency passes on a broken solver.

That standard has already paid for itself: it caught a local search returning
168 against a proven optimum of 60, and an "exact" scheduler that was not
exact.

```bash
make test        # every test/sql/*.test
make check-docs  # every SQL example in README, docs/, examples/ and the skills,
                 # and every examples/*/*.sql script with its assertions
```

The runnable examples are tests too. Each `examples/<family>/*.sql` script
checks its own results with rows of booleans (`... AS every_bin_within_capacity`)
against an optimum proven in SQL, and `make check-docs` fails when a check turns
false, when a script asserts nothing, or when a function has no example.

`make test_siblings` is an **online, manual** check, not part of `make test`
and not run in CI: it downloads released sibling extensions and pipes their
output into the families (`test/sql_integration/*.sql`) — anofox_similarity's
BOM explosion into `opt_lotsize_by(bom_data := ...)`, anofox_forecast's
forecast and its interval into lotsize demand and demand scenarios, and
anofox_inventory's Wagner-Whitin cost against `opt_lotsize_exact`. A sibling
that cannot be downloaded is reported as SKIP-NETWORK, not as a failure. A
local build (its version is a commit hash) needs
`make test_siblings SIBLING_ARGS=--allow-metadata-mismatch`.

## Telemetry

Anonymous usage telemetry, opt-out. See [TELEMETRY.md](TELEMETRY.md).

## License

BSL 1.1 — see [LICENSE](LICENSE).

## Related

- [anofox-inventory](https://github.com/DataZooDE/anofox-inventory) —
  replenishment and inventory policy (EOQ, safety stock, lot-sizing). Composes
  with this extension; no name collisions.
- [anofox-forecast](https://github.com/DataZooDE/anofox-forecast) — time
  series forecasting.
- [anofox-statistics](https://github.com/DataZooDE/anofox-statistics) —
  statistical tests and models.
