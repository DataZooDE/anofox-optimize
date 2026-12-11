# Changelog

## v2026.12.10

Fixes from a post-release review of v2026.12.05/v2026.12.06. Several results were labelled `'exact'` that were
not proven; if you stored or ranked on `guarantee` or `proven_optimal` from those releases, re-run the affected
calls listed below.

### Fixed: `'exact'` claims that were not proven

- **MIP members on small-valued instances** (`mckp_exact`, `knapsack_md_exact`, `pack_vector_exact`,
  `lotsize_exact`, `transport_mip`, and every `best_of` that uses them). HiGHS judges optimality with absolute
  tolerances, so with costs or values far below 1 it stopped at a fraction of the optimum and reported it
  optimal: `mckp_exact` with values ×1e-10 returned 20495 (rescaled) against 23545, labelled `'exact'`. The
  objective is now scaled to a largest |cost| of 1 before solving (ordinary instances are passed as before), the
  solver's absolute MIP gap is 0, and a result is `'exact'` only when the plan meets the solver's own dual bound
  within a relative 1e-6. Otherwise it is `'feasible'` with the real bound and gap.
- **Heuristics on small-valued instances.** "The answer meets its bound" used a tolerance of
  `1e-9 · max(1, |x|)`, so below about 1e-9 every heuristic met its bound: `knapsack_md_greedy_dominant` at
  ×1e-13 returned 16210 `'exact'` against an optimum of 16250. The comparison is now purely relative, the same
  rule (`solver::Agrees`) in every family. The public `gap` formula is unchanged.
- **`lotsize_exact` at large demand.** The setup link `x ≤ big_m · y` let a lot ride on `y ≈ 9e-9` (inside the
  solver's integrality tolerance) and pay almost none of its setup; reading the plan then charged the full setup,
  and the costlier plan was labelled `'exact'` (horizon demand 1e8: 2000 against 1180). The plan is now re-solved
  with the rounded setups fixed, the cheaper reading is returned, and it is `'exact'` only when it meets the
  solver's dual bound; at extreme demand ratios the answer may now be `'feasible'` with its gap.
- **`proven_optimal` was 1.0 for proven-infeasible results** in every `_objectives_by` except `mckp`. A
  proven-infeasible result is `'exact'` about the infeasibility but has no plan; `proven_optimal` is now 1.0
  only for `'exact'` with a plan (bound not NULL). A search ranking on it rewarded plans that do not exist.

### Fixed

- **Grouped `_by` with a pairs table matched by (group, id)** raises an error when a pair is labelled with a
  group that is not in the data (`'b'` against `'B'`), naming the label and the groups. Before, that group was
  solved with every pair 0 and reported `'exact'` 0.
- **`transport_*` keeps the plan of the last objective stage that solved** when a later stage fails (time
  limit, solver error), and returns it as `'feasible'`. Before, a valid plan was discarded and the result was
  `'refused'` with no flow. A proven-infeasible transport model is `'exact'`, not `'refused'`. A solve that
  stops before it has any plan (time limit, numerical failure) is still `'refused'` with the reason in
  `status`; the docs now say so (`transport_mip` with `single_source` on supplies around 1e9 can stall).
- **`mckp_*` heuristics no longer name a budget** in `violated` when only the heuristic failed: the budget its
  attempt overran need not be binding (`lp_rounding` solved such an instance exactly). `violated` is set when the
  infeasibility is proven (`guarantee = 'exact'`).
- **`lotsize_*` demand coverage** uses a relative tolerance: a shortfall is no longer waved through because the
  demand is small.
- `schedule_*` validation errors count jobs and setup entries from 1, like SQL lists.

### Changed

- **`schedule_exact` above 14 jobs returns a `'refused'` row** (every other field NULL) instead of raising an
  error, like `sequence_exact`, `knapsack_md_exact` and `pack_vector_exact`. A `schedule_by` with
  `algorithms := [..., 'exact']` over many groups now answers the groups within the limit instead of failing.

### Docs and examples

- The README's bounds paragraph described the scheduling bound as cheapest-setup and the waves bound as L1;
  both changed in v2026.12.06 (scheduling: the proven optimum up to 10 jobs; waves: the fractional relaxation).
- One definition of `'feasible'` and `'refused'` in the README, theory 06, guide 04 and the certificates
  example; `lotsize_*`'s `not_found`; both forms of `violated` (`capacity[r1,p3]` from the scalar,
  `capacity[oven,p3]` from `lotsize_by`); the scheduling bound's label-budget caveat.
- `make check-docs` treats a boolean in a row with other values as a check unless the column is a known
  decision (`listed`, `selected`, ...). Before, checks such as `every_job_once` next to a `model_id` could not
  fail.
- Example checks that could not fail or asserted the wrong rule: the scheduling limit is checked by behavior
  (14 jobs proven, 15 refused), not by the description text; the certificates example asserts
  "'exact' implies optimal" (not the converse), pins its `'feasible'` demo, checks the bound's side, and checks
  that proven-infeasible results are not `proven_optimal`.

## v2026.12.06

Fixes found while writing the runnable examples, shipped before v2026.12.05 goes to the community registry so
that the registry gets one breaking release, not two in a row.

### Breaking

- **`schedule_*` rejects negative priorities and setup times.** A negative priority rewards lateness and a
  negative setup runs the clock backwards; either made `schedule_exact`'s pruning unsound, so it could label a
  wrong order `'exact'`. Like a negative processing time, they are now an error naming the entry.
- **`lotsize_*` `capacity_dual` is NULL on a resource that an item with `lot_multiple` uses.** With the setups
  and lot counts fixed, production is fixed and the dual was always 0, which read as "capacity is free".
- **Grouped `_by` macros match a pairs table by (group, id) when it has the group column.** With
  `group_col := 'line'` and a `line` column in the setup, substitution, covariance or schedule setup table, each
  group now uses its own pairs; a pair may repeat across groups but not within one. Without that column the
  behaviour is unchanged (pairs matched by id across every group).

### Added

- **`sequence_exact`** (`opt_sequence_exact`): Held-Karp over the setup matrix, correct for one-way setups,
  `'exact'` up to 15 jobs and `'refused'` above. `sequence_best_of` runs it up to 15 jobs and is then proven;
  `sequence_by` and `sequence_objectives_by` accept `'exact'`. The heuristics' descriptions now say they are
  weak on one-way setups (2-opt reverses segments and pays the setups backwards; `best_of` was 1.34–2.2× the
  optimum in 13 of 36 asymmetric variants before).
- **Transport baselines carry a bound.** `proportional` and `priority_fill` solve the objective's LP for
  `bound` and `gap` (NULL above the LP limit, at the time limit, or for min_cost with `single_source`). They
  report `'exact'` only when they match the LP on every stage of the objective, not just its headline: under
  `fair_share` pro-rata meets the min-fill bound while paying almost twice the freight.

### Changed

- **Scheduling heuristics' bound is the proven optimum up to 10 jobs.** Each member runs `schedule_exact`'s
  dynamic program only to certify its own order (about 2 ms per call at 10 jobs, far more than the dispatch
  rules themselves); above 10 jobs the old relaxation stays. `schedule_exact`'s dominance test lost a 1e-12
  tolerance that could drop a better state, and its clock adds times in the scorer's order.
- **`knapsack_best_of` proves decimal weights up to six places** (tonnes to the gram), when the scaled table
  fits the memory and cell limits; the selection is still re-checked by the ordered sum in doubles against the
  original capacity, and only a DP answer that passes is `'exact'`.
- **`mckp_lp_rounding` stays a member, and says where it falls short.** It differed from `mckp_exact` on 19 of
  279 brute-forced test instances; the smallest (3 units, 2 options) is in the tests, and the cause (the repair
  scores a downgrade by the overrun removed, not the budget freed) is in its description.

### Docs and examples

- **Runnable, self-checking examples** in `examples/<family>/` (anofox-forecast's layout): for every family a
  README and a `synthetic_<family>_examples.sql` script that walks a business case from the scalar call to the
  `_by` long form and the `_objectives_by` comparison, plus `examples/certificates/` for `guarantee`, `bound`,
  `gap`, the solver settings, `refused` and infeasible results. Each script asserts its own results:
  feasibility summed in item order, an optimum proven in SQL, the weak member measurably worse.
- `make check-docs` (and the CI doc-snippet job, on both DuckDB lines) runs every example script whole and fails
  on an error, on a false check, on a script that asserts nothing, and on a canonical function that no example
  names. The `examples/*/README.md` SQL blocks are checked like any doc.
- Docs: a theory page on the LP/MIP families and the result certificate (`docs/theory/06-lp-mip-families.md`);
  the multi-table inputs of the planning families in *Working With Your Tables*; feasibility checks for
  allocation and lot sizing and a table of what each `guarantee` claims in *Validating Results*; the new members'
  limits, bounds and complexity in *Complexity and Limits*; the family guides indexed.

## v2026.12.05

A breaking release: an LP/MIP backend behind fixed problem templates, a checkable claim on every result, explicit
economic assumptions, and five new families (#37–#43). Producers implement contract 2.

### Breaking

- **Every result carries a certificate (#38).** Every scalar result STRUCT gains `guarantee, bound, gap` as its
  last three fields; every `_by` long form gains the same three columns right before `row_order`; every
  `_objectives_by` summary gains the metrics `bound`, `gap` and `proven_optimal`. `guarantee` is `'exact'`,
  `'feasible'`, `'heuristic'` or `'refused'`; `bound` is a proven bound on the objective each description names.
- **Producers are tagged `anofox.contract = '2'`.** The shared `anofox_contract_version()` still returns `'1'`.
- **The knapsack fallback is no longer silent.** `knapsack_best_of` (and its alias `knapsack_exact`) reports
  `'exact'` only when its dynamic program ran on exact units; past its limits it returns its greedy answer
  labelled `'heuristic'`, with the Dantzig bound.
- **One assortment family (#39).** Every `assortment_*` member takes a required fifth argument
  `demand_on_delist`: `'cannibalize'` or `'recapture'` (`'cannibalise'` is an error that names `'cannibalize'`).
  `assortment_by` and `assortment_objectives_by` require `demand_on_delist :=`. The value is echoed in the result
  (`demand_on_delist` field after `captured_margin`) and in the long form (column after `listed`).
- **`assortment_recapture_*` is removed** (4 scalars and 2 producers, each under both names): use
  `demand_on_delist := 'recapture'`. Guide 02 has a migration table.
- **`sequence_by` and `sequence_objectives_by` refuse data with a `due`, `due_date` or `deadline` column** (any
  case) and point to `schedule_by`; `ignore_due := true` overrides. The scalar `sequence_*` members are unchanged.

### Added

- **HiGHS LP/MIP backend (#37)**, v1.16.1 (MIT), pinned as `third_party/highs` and compiled into the extension on
  every platform, DuckDB-Wasm included: no shared library, no dlopen, hidden symbols. Families build fixed
  templates; users never write constraints. Every row belongs to a named constraint group, and an infeasible
  model returns `status = 'infeasible'`, no plan, and the group that cannot be met (`'capacity[oven,p3]'`,
  `'budget[1]'`). Solves are single-threaded with a fixed seed. Settings: `anofox_optimize_time_limit` (seconds,
  default 10, 5 on DuckDB-Wasm) and `anofox_optimize_mip_gap` (default 0). An answer cut off by the time limit is
  `'feasible'` and may differ between machines.
- **`mckp_*` (#40):** one option per unit under one or more budgets (`greedy_incremental` weak, `lp_rounding`,
  `exact`, `best_of`), with LP-relaxation shadow prices per budget; `mckp_by` / `mckp_objectives_by`, output
  schema `choice`.
- **`lotsize_*` (#41), all three phases:** capacitated lot sizing over items, periods and resources with setup
  costs and times, minimum lots, lot multiples and backlog (`lot_for_lot` weak, `silver_meal_capacitated`,
  `exact`, `best_of`); a bill of materials with dependent demand inside the model (anofox-similarity's
  `parent_material_id, child_material_id, quantity_per` shape; a cyclic BOM is an error); two-stage sample
  average approximation over demand scenarios, optimal for the sample given. `lotsize_by` / `lotsize_objectives_by`,
  output schema `plan`. A missing capacity is an error, never 0.
- **`transport_*` (#42):** allocate scarce supply to customers over lanes, with `objective := 'min_cost' |
  'max_priority_fill' | 'fair_share'` and optional `single_source` (`proportional`, `priority_fill` weak, `lp`,
  `mip`, `best_of`), shadow prices per source; `transport_by` / `transport_objectives_by`, output schema `flow`.
- **`knapsack_md_*` and `pack_vector_*` (#43):** selection and bin packing under several capacities at once
  (weight and volume, CPU and RAM), feasible in every dimension by the ordered sum; `exact` members are MIPs and
  refuse above 100 items (knapsack) and 40 items (packing). Producers take one row per item and dimension.
- **`anofox.requires` and `anofox.assumes` tags** on every producer and scalar member: what a family needs of its
  input and the economic assumption it makes.
- **A realistic end-to-end use case per issue**, each with synthetic data, an optimum proven independently in SQL
  (enumeration, DP, construction, MODI potentials) and a weak member measurably worse:
  `test/sql/usecase_{guarantee,assortment,mckp,lotsize,transport,vector}.test`.
- `make check-linkage` (`scripts/check_linkage.py`): fails when the built extension needs a shared library
  beyond the platform runtime. OpenSSL (telemetry) is linked statically on every native build.

### Changed

- `scripts/visualization_pickup.py` expects contract 2 and the new producers; the `choice`, `flow` and `plan`
  schemas are checked for discovery only until anofox-visualization plots them.
- GCC builds compile the extension with `-fno-gnu-unique` in every configuration, not only Debug: against
  DuckDB v1.5.6, GCC 13 otherwise failed to link the loadable extension ("multiple definition of
  `duckdb::LogicalType::VARCHAR`").
- `make test_siblings` (`scripts/sibling_integration.py`, `test/sql_integration/`): an online, manual check that
  feeds anofox_similarity's BOM explosion, anofox_forecast's forecasts and anofox_inventory's Wagner-Whitin into
  `lotsize_*`. Not part of CI.
- The skills, the guides (new `docs/guides/families/`) and the README cover the new families, the certificate
  and the guards.

### Fixed

- **`schedule_best_of`'s description overclaimed.** It said it "runs every scheduling algorithm … never loses to
  any single member", but it deliberately leaves out `schedule_exact` and can lose to it (55 against 47 on a 5-job
  instance, now in `test/sql/scheduling.test`). The description, the skills and the guides now say so.
- **`schedule_local_search`'s description understated it.** It still described adjacent-pair swaps, the version
  that returned 168 against an optimum of 60. The code swaps any pair and relocates jobs.
- **Skills, after a multi-agent review and a trigger test with business-language prompts:**
  - `solve` shows both assortment families and asks which one applies, instead of only the recapture one.
  - `evaluate` no longer compares `captured_margin` across the two assortment families.
  - Feasibility checks in `evaluate` and guide 04 reject unplaced, out-of-range and empty bins, and invalid
    portfolio weights. Checks that only compared lengths had passed an assignment of `[1, 0]`.
  - The packing lower bound is computed per group and with a rounding tolerance.
  - A long-form feasibility check and recomputations of the schedule and assortment objectives were added.
  - `as_given` in a `*_by` long form is documented as item-id order, with a scalar example that baselines
    today's order.
  - The skills say to join results back through a unique key.
  - `formulate` no longer says `pack_bin_completion` finds the optimum on triplet instances.
  - `formulate` and `evaluate` agree on the knapsack DP limits and the baselines.
  - `formulate`'s description uses business wording instead of function names.
  - Capacity loads in the examples use the item-order `list_sum`.
- **`make check-docs` asserts checks.** A block whose result row is made only of booleans fails when one of
  them is false. Before, an example check that reported false still counted as PASS.

## v2026.11.23

Same extension code as v2026.11.21; the DuckDB v1.5.6 binaries now carry the release tag as their version.

### Fixed

- The DuckDB v1.5.6 binaries report the release tag as their extension version, not the short commit SHA:
  v1.5.6's `duckdb_extension_generate_version` passes `--match` with literal single quotes, so no tag matched.
  `extension_config.cmake` now passes `EXTENSION_VERSION` itself when HEAD is on a `vX.Y.Z` tag (#34).

## v2026.11.21

Builds on **DuckDB v2.0.1** (the 2.0 line moves from v2.0.0) and v1.5.6. No solver behavior changed. The 2.0.1
binaries are now also deployed to get.erpl.io, next to the v1.5.6 ones.

### Changed

- The `duckdb` submodule, and so the local default build, is DuckDB v2.0.1; `extension-ci-tools` follows to
  `v2.0-cyanoptera`. CI builds, smoke-tests, checks the docs against and deploys both v2.0.1 and v1.5.6 (#32).
- The deploy arch matrix comes from each line's own extension-ci-tools ref, so the v1.5.6 deploy keeps
  `osx_amd64`, which the 2.0 line no longer builds (#32).
- `make check-docs`, `scripts/generate_api_reference.sh` and the ubuntu-26.04 CI smoke step LOAD the built
  extension file: the DuckDB 2.0 shell no longer links it statically (#32).

## v2026.11.13

anofox-optimize is now a **Claude Code plugin** with five workflow skills, and every SQL example in the README, `docs/`
and the skills runs in CI against the packaged extension, gating the v1.5.6 deploy. `schedule_exact`'s description
now states its real limit (14 jobs, not 16). No solver behavior changed. The community v1.5.6 wasm build still does
not load in v1.5.6 DuckDB-Wasm (#28, upstream toolchain); use v2.0.0 Wasm in the browser.

### Added

- **Claude Code plugin** (`/plugin marketplace add DataZooDE/anofox-optimize`,
  `/plugin install anofox-optimize@anofox-optimize`): five skills cut by workflow
  stage (`anofox-optimize-formulate`, `-data-prep`, `-solve`, `-evaluate`,
  `-visualize`) that together cover every function. `make check-docs` runs their
  examples too, fails on a function no skill covers, and on a plugin version behind
  the newest release; `make bump-plugin` sets them in the release commit, and the
  v1.5.6 deploy waits for the check. Guide: [Using With Claude Code](docs/guides/05-using-with-claude-code.md).
- **`make check-docs`** and a CI job of the same name (`Doc snippets`, against the packaged
  v1.5.6 artifact in the official CLI): every ```sql example in the README and `docs/` runs
  against the built extension, and every function name they mention must be registered.

### Fixed

- `schedule_exact`'s description said it refuses more than 16 jobs; the code refuses more
  than 14. The description now takes the number from the code.
- The feasibility checks in the getting-started and validation guides summed bin loads with
  an unordered `sum()`; they now use `list_sum` in item order, the rule the solvers follow
  since v2026.11.7. Signature-only snippets are `text` blocks, and the README's plot example
  installs anofox_visualization and packs `cartons` at the capacity the rest of the README uses.

### Known issues

- The community **v1.5.6 wasm** build does not LOAD in a v1.5.6 DuckDB-Wasm host
  (#28: community-extensions builds the v1.5.6 line with the v2.0 ci-tools, an i64 ABI
  mismatch). v2.0.0 Wasm and native are fine. A weekly `Community wasm check` job runs the
  harness on the community artifact and turns green when it is fixed upstream.

## v2026.11.7

**Breaking:** `knapsack_exact` is an alias of `knapsack_best_of` and no longer raises past its limits. A bin, wave or
knapsack selection fits when its sizes, summed in item order in doubles, are within capacity, for every family;
decimal inputs such as 0.1 + 0.2 at capacity 0.3 used to come back over capacity by the last digit. The knapsack
DP budget defaults to 64MB in DuckDB-Wasm.

### Breaking

- **`knapsack_exact` is now an alias of `knapsack_best_of`** (`anofox_optimize_knapsack_exact` and
  `opt_knapsack_exact` set `alias_of` to `anofox_optimize_knapsack_best_of` and carry its description), and it
  **no longer raises past the limits**: over 50 million table cells or over
  `anofox_optimize_knapsack_max_memory` it returns `best_of`'s best greedy answer, silently, and the "exact
  knapsack needs …" errors are gone. Why: inside the limits the two always returned the same value (on a
  1,000-instance sweep they differed only in which of two equally valuable selections a tie kept, on 45 rows),
  and a member that matches another on every instance gives a search nothing to choose between (AGENTS.md,
  "a family needs spread"). The proven optimum now holds only where the DP ran, and nothing in the result says
  whether it did: keep the instance within the limits, or raise the budget, to rely on it. `knapsack_by` still
  accepts `'exact'`, which returns what `'best_of'` does, so saved algorithm lists keep working.

### Changed

- **"Fits" in `knapsack_*` is strict in doubles**: the selected weights, summed in item
  order in doubles, are at most the capacity, with no tolerance, and `total_weight` is exactly that sum
  (what a SQL `list_sum` over the selected weights in item order returns). So
  `opt_knapsack_exact([1.0, 1.0], [0.1, 0.2], 0.3)` now takes one item, value 1, not both: 0.1 + 0.2 is
  0.30000000000000004 in doubles. When the DP's answer fills the capacity in 0.0001 units but sums over it
  in doubles, `knapsack_exact` and `knapsack_best_of` drop the item whose removal costs least, or take the
  best selection one unit lighter, which the table already holds, if that is worth more. `knapsack_exact`
  also runs both greedy members and never returns less than they do. Its proven optimum now needs weights
  and capacity in multiples of 0.0001 whose sums are exact in doubles (integers, halves, quarters); on
  1,000 instances with weights in steps of 0.1 it fell short of the strict optimum on 10. Integer-weight
  results are unchanged. For weights finer than 0.0001, which the DP rounds up, the descriptions no longer
  claim optimality, for the rounded weights or otherwise: with values [10, 6, 6], weights
  [0.00008, 0.00006, 0.00006] and capacity 0.00012, `knapsack_exact` and `knapsack_best_of` return 10 while
  {6, 6} fits and is worth 12.
- **`wave_*` may ship an order sooner**: the item-order repair can move an order into an earlier wave than
  its algorithm placed it; the descriptions say so, and `avg_weighted_wave` is computed from the waves returned.
- **`anofox_optimize_knapsack_max_memory` defaults to `'64MB'` in DuckDB-Wasm** (still `'512MB'` natively).
  The DP table is a plain allocation outside DuckDB's buffer manager, and in DuckDB-Wasm every thread
  allocates from one shared 32-bit heap of 2–4 GB, so a few threads' 512MB tables could crash the page.

### Fixed

- **No knapsack member returns `total_weight > capacity` in doubles any more.** `knapsack_exact` and
  `knapsack_best_of` took `[0.1, 0.2]` at capacity 0.3 and reported a `total_weight` of
  0.30000000000000004, which a strict checker calls infeasible; on a 1,000-instance sweep of weights in
  steps of 0.1 that happened on about one row in ten. `knapsack_greedy_ratio` and `knapsack_greedy_value`
  were over on about one in 25 there too: they checked a running load summed in their own order, while
  `total_weight` sums in item order, and the two can differ in the last bit.
- **No `pack_*` bin and no `wave_*` wave is over capacity in item order any more.** The rule is now one for
  every family, stated in AGENTS.md: a bin, wave or knapsack selection fits when its sizes, summed in item
  order with `list_sum` in doubles, are within capacity, and a checker must use that ordered sum, since an
  unordered `sum()` has no defined order. The members tracked a running load in placement order, so
  `opt_pack_first_fit_decreasing([0.1, 0.2, 0.3], 0.6)` put all three in one bin (0.3 + 0.2 + 0.1 is 0.6,
  but 0.1 + 0.2 + 0.3 is 0.6000000000000001) and `opt_wave_priority_first` likewise. Every member now ends
  in one shared repair (`src/include/item_order_fit.hpp`): while a bin or wave is over, its smallest item
  (for waves, its lowest-priority order) moves to the first other one it fits, else to a new one. Ids stay
  1-based and contiguous, and `avg_weighted_wave` is computed from the final waves. On 2000 sets of twelve
  sizes in steps of 0.1 at capacity 1.0, the repair added one bin on 2 sets for first-fit-, best-fit-decreasing
  and bin completion and none for `pack_best_of`, and one wave on 2 sets for `wave_fewest_waves`; on integer
  sizes no result changed. The repair may move an item into an earlier bin or wave; `pack_next_fit` and
  `wave_as_given` place in item order and never need it. `pack_local_search` accepts a move only when the
  receiving bin fits in item order, so the repair never reopens a bin it emptied (it beats
  first-fit-decreasing on 10 of those sets, not 8).

## v2026.11.6

The wasm build loads in DuckDB-Wasm (#9), and the community registry builds `wasm_eh` and, again, DuckDB
v1.5.6 (#8). Every published wasm artifact had failed `LOAD`. `knapsack_best_of`, and so `knapsack_by`'s
default, is exact wherever `knapsack_exact` can solve the instance, and no knapsack function returns an
over-capacity answer any more. The knapsack, sequence, assortment and portfolio decisions plot too
(#19, #20). They render correctly once anofox-visualization ships DataZooDE/anofox-visualization#1001;
v2026.11.5 facets every producer's plot, these and `pack_by`/`wave_by` alike, by `row_order`.

### Added

- **`selection`, `sequence` and `weights` producers** (#19, #20): the long forms are tagged in
  `duckdb_functions()` with `anofox.contract = '1'` and the schema they already returned, so `anofox_plot(t)`
  draws them. No column changes.
  - `knapsack_by`, `assortment_by` and `assortment_recapture_by` return `selection`: a bar per item, picked or not;
  - `sequence_by` returns `sequence`: a step line of the cumulative setup, one step per position and item;
  - `portfolio_by` returns `weights`: the weight per asset.
- The visualization pickup check renders these five and checks their values: every item a bar of its measure
  and its picked flag, every step at its cumulative setup, every asset a segment of its weight.
- **DuckDB-Wasm runtime test** (`test/wasm`, from anofox-forecast): the whole `test/sql` suite runs in
  DuckDB-Wasm under Node against the v1.5.6 `wasm_eh` artifact, and the v1.5.6 deploy waits for it.
  The harness compares the way DuckDB's own runner does: integers exactly (BIGINT keeps its precision),
  text exactly, doubles within 1e-9 relative, by each column's real type. It checks column and row
  counts first, and fails on any record keyword it does not support or any record that runs over 60 s.
  `extension-upload.sh` LOADs the exact bytes and runs `test/wasm/post_upload_smoke.test` on them
  before the first upload, so an artifact that fails never reaches the versioned or latest path.
  After the upload the deploy job confirms that what it published is byte-identical to those bytes
  (`scripts/extension-verify-upload.sh`).
  `make audit` runs the self-tests of the section walker and of the comparator, and `make test_wasm`
  runs the suite against `build/wasm_eh`.
- **`wasm_eh` in the community registry**: the descriptor no longer excludes it. `wasm_mvp` stays excluded,
  because there an extension's errors reach the caller as `_setThrew is not defined` instead of their
  message. `wasm_threads` stays excluded because nothing tests it (no Node bundle).
- **`anofox_optimize_knapsack_max_memory`** (default `'512MB'`, DuckDB size strings such as `'2GB'`): the
  largest table `knapsack_exact` and `knapsack_best_of` build for their dynamic program, next to the
  existing 50-million-cell limit. The table needs 8 bytes per capacity unit plus one bit per cell, so one
  item at a large capacity could pass the cell limit and still need hundreds of MB. Over the budget
  `knapsack_exact` raises, naming the setting and its value. NULL, negative and unlimited (`'none'`)
  values are rejected.

### Changed

- `knapsack_best_of` also runs the exact DP whenever `knapsack_exact` would accept the instance (both
  limits above, one shared check), so it is the proven optimum there for weights in multiples of 0.0001;
  beyond them it still returns the best greedy answer without raising. `knapsack_by`'s default
  `['best_of']` is therefore exact on small instances — on a five-crate fixture it went from 31 to the
  optimum of 36 — and pays the DP's cost once per group. The DP is skipped when greedy provably is the
  optimum (every positive-value item fits, nothing fits, or the best-ratio prefix fills the capacity
  exactly), which helps only on such instances.
- Items heavier than the capacity no longer influence `knapsack_exact`'s weight scaling, so one
  irrelevant `123.4567` no longer multiplies the table by 10^4.

### Fixed

- **wasm artifacts LOAD in DuckDB-Wasm** (#9). Two defects, each enough on its own to break `LOAD`:
  - the PostHog telemetry client was compiled into the Emscripten build, which left 25 `SSL_*`/`TLS_*`
    functions as unresolved imports (`t is not a function`). Telemetry is now off under Emscripten, as
    on MinGW, and vcpkg skips `openssl` for `wasm32`. Native builds keep telemetry;
  - `scripts/extension-upload.sh` appended a second `duckdb_signature` section to an artifact that
    already ended with one (`Unknown ABI type of value '208'`). It now replaces the 256-byte placeholder
    in place, as for native binaries, and `scripts/wasm_signature_sections.py check` requires exactly one
    section before signing and again on the signed artifact. Ported from anofox-forecast#272.
- **`SET anofox_telemetry_enabled = false` works in every build.** The wasm and MinGW builds, which have no
  telemetry, did not register the `anofox_telemetry_*` options, so the documented opt-out failed with
  "unrecognized configuration parameter". The options now exist everywhere; there they change nothing, and
  `anofox_telemetry_enabled` defaults to `false`.
- **`knapsack_exact` could return an over-capacity answer.**
  - Weights not whole at the 10^4 scale were rounded to NEAREST inside the DP table, so an item could
    weigh less there than it really does: `opt_knapsack_exact([1.0, 1.0], [0.00004, 0.00004], 0.00007)`
    took both, 8e-05 against a capacity of 7e-05. Such weights are now rounded UP and the capacity down.
  - An absolute 1e-9 tolerance treated near-whole weights as whole, rounding them DOWN:
    `[3.0000000005, 3.0000000005]` at capacity 6 took both (6.000000001), and `[5e-10]` at capacity 0 was
    taken. The tolerance is now a few ulps relative to the value, and a positive weight never becomes 0
    table units.

  Every answer now fits. It is the proven optimum when weights and capacity are multiples of 0.0001, and
  optimal for the rounded-up weights otherwise. `total_weight` is still the sum of the original weights.
- `knapsack_exact` on an instance where no item fits, the empty list included, returns the empty
  selection without building a table: `opt_knapsack_exact([], [], 1e12)` tried to allocate 8 TB.

## v2026.10.26

**Breaking:** every index the solvers return is a 1-based BIGINT, the SQL convention (#7). Producers gain `row_order`.

### Breaking

- **Every index is a 1-based BIGINT, the SQL convention** (#7):
  - `pack_*` bins: `assignment` now runs 1..`bins_used`; it was 0-based;
  - `sequence_*` and `schedule_*`: the `order` lists are 1-based positions, so `items[order[k]]` is the
    *k*-th item; they were 0-based;
  - `wave_*` was already 1-based, and `avg_weighted_wave` is unchanged;
  - the index lists and `bins_used` are `BIGINT` instead of `UBIGINT`, so they can index a list directly.
    DuckDB has no implicit `UBIGINT` → `BIGINT` cast for that.

  Callers that added 1 to present a bin, or looked up `items[order[k] + 1]`, must drop the `+ 1`.
  `matrix_from_triples(…, index_base)` and the matrix layouts are unchanged, including the schedule
  matrix's row 0 for the virtual start.

### Added

- **`row_order`**, the last column of every `*_by` / `*_objectives_by` producer: a BIGINT numbering the
  table 1..n in the producer's own order (anofox-statistics#242). `anofox_plot_*` sorts rows, and this
  column lets a consumer keep the producer's order.

## v2026.10.25

optimize joins the anofox integration contract: decisions plot in anofox-visualization with `anofox_plot(t)`.
The community build also returns for DuckDB v1.5.6 (#8).

### Added

- **anofox integration contract** (#6): decisions plot in
  [anofox-visualization](https://github.com/DataZooDE/anofox-visualization) with no hand-written unnest SQL.
  - Table macros run the solvers over a table's rows and return one row per item:
    - `pack_by` and `wave_by` return the contract's `assignment` schema (bin or wave, item, size, capacity);
    - `schedule_by` returns the `schedule` schema, a Gantt chart (resource, task, start, end, setup, due,
      tardiness, status).
  - `pack_objectives_by`, `wave_objectives_by` and `schedule_objectives_by` return the solvers' objectives as
    the `summary` schema.
  - `algorithms :=` names the family members to run, and each becomes a `model_id`, so algorithms compare
    in one plot. `group_col :=` splits the rows into instances.
  - `knapsack_by`, `sequence_by`, `assortment_by`, `assortment_recapture_by` and `portfolio_by` return the other
    families' decisions one row per item. The contract has no schema for these yet, so they are not tagged.
    Their `*_objectives_by` are tagged `summary`.
  - Matrix inputs are pairs tables with the columns `(from_id, to_id, value)`: `setup_data` (schedule,
    sequence), `substitution_data` and `covariance_data`. A missing pair is 0, a duplicate is an error, and a
    covariance pair given once counts both ways.
  - Each macro exists as `anofox_optimize_*` and `opt_*`. The producers are tagged in `duckdb_functions()`
    (`anofox.contract = '1'`, `anofox.output`), and every optimize function carries
    `anofox.family = 'optimize'`.
  - `anofox_contract_version()` returns `'1'`. It is registered only if no other anofox extension has
    registered it.
- **Visualization pickup check**: the built extension next to a released anofox_visualization in the
  official DuckDB CLI. It runs as `scripts/visualization_pickup.py`, `make test_visualization`, and a CI job
  that deploy waits for. It checks both load orders and the tags, and runs every producer's output through
  `anofox_plot`, which must detect its schema; items and jobs must keep their sizes and times.
- `scripts/generate_api_reference.sh` lists table macros with their parameter names.

## v2026.10.22

Builds on **DuckDB 2.0.0** and v1.5.6 (1.4.x is no longer supported).

- Support DuckDB v2.0.0 alongside v1.5.6 using shared compatibility helpers.
- Return NULL from matrix-from-triples when any outer triple list is NULL.
- Cover NULL rows, reused chunks, and constant list/struct results in SQL tests.

## v2026.09.26

First release. Versions use CalVer (`vYYYY.MM.DD`, the date the binary set was cut),
matching the rest of the anofox and erpl extensions.

### Documentation

- All 80 catalog entries document themselves in `duckdb_functions()`: description,
  runnable example, real parameter names and categories, up from 40 of 80. An agent
  connected to a DuckDB database can only learn what an extension does by querying that
  view.
- Aliases (`opt_*`) now carry the full description alongside `alias_of`, rather than
  being left bare. An agent handed the short name should find documentation at the short
  name, not have to follow a pointer. The prompt-size concern that motivated the old
  behaviour moved to anofox-evolve, which renders an alias as a bare signature tagged
  `[alias of ...]`.
- Parameter names come from the `ReadList()`/exception strings in the implementations, so
  a caller who hits `processing_times must be >= 0` can find the argument being
  complained about.


First release. Combinatorial **decision** algorithms as DuckDB functions,
so an LLM-driven search can change algorithm by editing text.

### Added
- Bin-packing family, all sharing one signature so swapping an identifier
  swaps the method and nothing else:
  `first_fit_decreasing`, `best_fit_decreasing`, `worst_fit_decreasing`,
  `next_fit`, `local_search`, `bin_completion`, `best_of` — each under a
  canonical `anofox_optimize_pack_*` name and a short `opt_pack_*` alias.
- `anofox_optimize_version()`, stamped by the build.
- Anonymous usage telemetry, off with `SET anofox_telemetry_enabled=false`.
- `docs/API_REFERENCE.md`, generated from `duckdb_functions()` rather than
  hand-written, by `scripts/generate_api_reference.sh`.

### Added since the initial packing family
- Knapsack (`greedy_ratio`, `greedy_value`, `exact`, `best_of`), wave batching,
  sequencing, scheduling, assortment and portfolio families — eight families,
  40 functions, each with a canonical `anofox_optimize_*` name and a short
  `opt_*` alias registered as a TRUE alias (`alias_of`) carrying no duplicate
  documentation.
- `anofox_optimize_assortment_recapture_*`: the delisting economics, where a
  dropped product's demand flows to listed substitutes. Distinct from
  `assortment_*`, which models cannibalisation among listed products. The two
  take identical arguments and answer opposite questions, so every description
  now opens with its MODEL and names the sibling family.
- `anofox_optimize_schedule_exact`: the proven optimum for at most 14 jobs,
  refusing larger inputs with an error naming the heuristic to use instead.
- `anofox_optimize_matrix_from_triples`: build a row-major matrix from
  `(from, to, value)` rows, the shape tables actually store.
- `docs/guides/` (how-to) and `docs/theory/` (algorithms, guarantees, failure
  modes), plus `test/sql/pilot_scenarios.test`, which asserts against optima
  computed OUTSIDE this extension.

### Fixed
- Scheduling local search only tried adjacent swaps and returned 168 against a
  proven optimum of 60. It now also swaps arbitrary pairs and relocates a job
  to any position, and reaches 60.
- The first `schedule_exact` kept one label per (set, last job), which is wrong
  under sequence-dependent setups because the elapsed clock depends on the path
  taken; it returned 91, losing to a heuristic. Replaced with a Pareto frontier
  of (time, cost) labels per state.
- `portfolio_greedy_sharpe` could not improve when the holding limit equalled
  the minimum support; a swap phase was added (0.6156 -> 0.9004 on the fixture).
- Assortment local search could return an over-capacity packing by moving an
  item into the bin being dissolved.
- CI could not have passed: the pipeline enabled Rust and ran cargo jobs in a
  repository with no `Cargo.toml`, and referenced `_extension_smoke_test.yml`
  and `scripts/extension-upload.sh`, neither of which existed.
- Renamed `portfolio_top_return_optimised` to `_optimized`: American spelling,
  matching the extension's own name and every sibling.

### Notes
- `bin_completion` is a *bounded* completion heuristic (seed + exhaustive
  pairs + greedy top-up), not Korf's algorithm and not optimal. On a
  Falkenauer triplet instance it reaches 11 bins where every greedy member
  stalls at 12 and the optimum is 10.
- Every algorithm is checked for feasibility on an adversarial instance:
  one assignment per item, bin ids in range, no bin over capacity, never
  below the theoretical lower bound.
