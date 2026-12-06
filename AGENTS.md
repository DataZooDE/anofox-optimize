# anofox-optimize — notes for agents

Combinatorial **decision** algorithms as DuckDB functions.

## Why this exists

anofox-evolve's LLM-driven search could not cross algorithm families on
its combinatorial pilots. With only plain SQL available, a search on a
Falkenauer triplet bin-packing instance produced 15 textually distinct
candidates that all scored the same first-fit-decreasing result — 12 bins
against an optimum of 10. The premise *a text edit is an algorithm
change* needs the algorithms to exist as callable functions.

## The rule that shapes everything here

**A family shares one signature.** Swapping `opt_pack_first_fit_decreasing`
for `opt_pack_bin_completion` must change the method and nothing else, or
the search cannot explore methods by editing text.

**A family needs spread.** If every member returns the same answer on the
instances that matter, the family is decorative. Four greedy heuristics
all returned 12 bins on the triplet instance; `bin_completion` returning
11 is what makes the family worth exposing. Check spread when adding one.
A member that matches another on every instance is merged into it as an
alias: `knapsack_exact` always returned `knapsack_best_of`'s value inside
its limits, so it is now an alias of `best_of`.

**Include a deliberately weak member.** A search needs a poor-but-valid
option to move away from — hence `opt_pack_next_fit`.

## Non-negotiables

- **Never return an infeasible answer.** A search optimises against these
  functions, so a member that quietly returns an over-capacity packing
  simply wins. `test/sql/packing.test` checks feasibility for *every*
  algorithm: one assignment per item, bin ids in range, no bin over
  capacity, never below the theoretical lower bound. A bin, wave or
  knapsack selection fits when its sizes, summed in item order with
  `list_sum` in doubles, are within capacity, with no tolerance. A checker
  must use the same ordered sum: an unordered SQL `sum()` has no defined
  order, and in doubles 0.1 + 0.2 + 0.3 is 0.6000000000000001 while
  0.3 + 0.2 + 0.1 is 0.6. Every member once returned such a bin.
- **Never accept nonsense silently.** Negative and non-finite sizes each
  produced confident wrong answers before they were rejected.
- **A family must name its objective when another family shares its
  signature.** `assortment_*` and the former `assortment_recapture_*` took
  identical arguments and returned an identical struct, but score a shelf under
  opposite economics — cannibalisation among the listed, versus recapture
  from the delisted. Nothing in the data says which one a caller means.
  This is not hypothetical: a live search called the wrong one in 6 of 6
  runs and converged BELOW a trivial top-(margin*demand) ranking, 63% short
  of the optimum, because optimising one objective while being scored on
  the other is worse than not optimising at all. They are now ONE family
  with a required `demand_on_delist` argument and no default, and the
  description names both models with `MODEL:`. A shared boilerplate sentence
  would have hidden exactly this. Where one family's input could mean
  another's question (due dates in `sequence_by`), the producer refuses it and
  names the right family.
- **A fixture that cannot separate the members proves nothing.** Three
  pilots looked like "the search adds nothing" until their instances were
  checked: 43 distinct policies were scoring one identical value. Build the
  instance so the obvious heuristic is measurably far from optimal, compute
  the optimum independently (brute force, DP, enumeration), and assert on
  the gap — a test that only checks "runs without error" passes on a
  degenerate instance.
- **Descriptions must not overclaim.** `duckdb_functions()` is the single
  source of truth that anofox-evolve derives its prompt vocabulary from,
  so a description that overstates the algorithm poisons the search. Say
  what the code does, including its weaknesses.

## Skills

`plugins/anofox-optimize/` is a Claude Code plugin (marketplace manifest in
`.claude-plugin/`). Its five skills are cut by **workflow stage** —
formulate, data-prep, solve, evaluate, visualize — not by family: the
family list is in `duckdb_functions()` already, and the skills carry what the
catalog cannot, the path from a business problem to a checked decision.

- **Skills must not overclaim either.** They repeat the descriptions and
  the guides in workflow order; a skill that promises more than the code does
  misleads an assistant exactly as an overclaiming description misleads a
  search. Name the weak members and the limits, as the descriptions do.
- **Change the skill in the same PR** as any signature, description, limit or
  long-form column it mentions. `make check-docs` (and its CI job) runs every
  ```sql block in the skills, docs and README against the binary, fails on an
  unregistered function name and on a function no skill covers.
- **Bump the version at release:** `plugins/anofox-optimize/.claude-plugin/plugin.json`
  and every `SKILL.md` carry the newest `## vYYYY.MM.DD` in CHANGELOG.md, and
  `make check-docs` fails until they do, and the deploy job waits for that
  check. Run `make bump-plugin` in the release commit, right after writing the
  CHANGELOG heading. anofox-forecast's skills sat a release behind for weeks
  with no check to notice.
- The skills' examples run against `scripts/doc_snippets/fixtures.sql`; add a
  table there rather than weakening an example, and never to hide a real bug.
- **The runnable examples are tests** (`examples/<family>/`, anofox-forecast's
  layout). `make check-docs` runs every script whole, without fixtures, and fails
  on an error, on a check row with a false boolean, on a script that asserts
  nothing, and on a function no example names. An example that only runs proves
  nothing, the same lesson as the fixtures that could not separate members: each
  script asserts feasibility, an independently proven optimum and the weak
  member's gap on its own instance.

## Conventions

- Canonical `anofox_optimize_*` names with short `opt_*` aliases,
  registered as TRUE aliases (`info.alias_of`), as anofox-statistics does
  in 107 places and anofox-forecast in 38. Both entries carry the full
  description so lookup by either name works. anofox-evolve deduplicates
  aliases when rendering its prompt vocabulary.
- The alias SCHEME is a deliberate deviation. The siblings strip the
  namespace entirely (`anofox_stats_aic` -> `aic`, `anofox_fcst_ts_bias`
  -> `ts_bias`); applying that rule here would give bare `pack_best_of`,
  `wave_best_of`, `sequence_two_opt`, which are far likelier to collide
  with a user's own catalog than `aic` is. `opt_` keeps a namespace while
  staying short. Documented here because it IS a divergence, not an
  oversight — an earlier version of this file wrongly claimed the
  extension followed the statistics rule.
- American spelling throughout, matching the extension's own name and
  every sibling. `portfolio_top_return_optimised` shipped briefly and was
  renamed to `_optimized`.
- Version comes from the build (`EXT_VERSION_ANOFOX_OPTIMIZE`), never a
  hardcoded constant.
- Use `duckdb_compat` helpers for DuckDB API differences; no DuckDB-version `#if` at call sites.
- Scalar callbacks with all-constant inputs must return a `CONSTANT_VECTOR`, including NULL results.
- BSL 1.1, `datazoo-banner`, DuckDB v2.0.1 (submodule, local default) and v1.5.6 (CI).

## Layout

This extension is pure C++: the algorithms need no Rust crate. Telemetry,
`docs/`, `scripts/`, and CI workflows are present.

The LP/MIP backend is HiGHS, a pinned submodule in `third_party/highs`,
compiled INTO the extension with hidden visibility (no shared library, no
dlopen, DuckDB-Wasm included). `src/solver/highs_model.cpp` is the only file
that includes it: families build a fixed `LinearTemplate` whose rows carry a
constraint-group name, so an infeasible result can name what cannot be met.
Every solve runs single-threaded with a fixed seed. The extension must stay
dependency free: `make check-linkage` (`scripts/check_linkage.py`) fails on any
shared library beyond the platform runtime.

Every result ends with the certificate `guarantee, bound, gap`
(`src/include/guarantee.hpp`); a proven-infeasible result is `'exact'` with no
plan, and `'refused'` means outside the member's documented limits only.
