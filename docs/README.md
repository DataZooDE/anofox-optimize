# anofox-optimize documentation

Two tracks, deliberately separate.

## Guides — how to use it

Task-oriented, copy-pasteable SQL.

1. [Getting Started](guides/01-getting-started.md) — install, first optimization, reading results back
2. [Choosing a Family](guides/02-choosing-a-family.md) — matching your decision shape to a function
3. [Working With Your Tables](guides/03-working-with-your-tables.md) — lists, matrices, joins, per-group optimization
4. [Validating Results](guides/04-validating-results.md) — feasibility, bounds, tests that can actually fail
5. [Using With Claude Code](guides/05-using-with-claude-code.md) — the plugin, its five skills, and how they stay true

### Family guides (the LP/MIP-backed families)

- [Multiple-choice knapsack](guides/families/mckp.md) — one option per unit under one or more budgets (`opt_mckp_*`)
- [Lot sizing](guides/families/lotsize.md) — capacitated production plans, BOMs, demand scenarios (`opt_lotsize_*`)
- [Supply allocation](guides/families/transport.md) — sources to sinks under shortage (`opt_transport_*`)
- [Multi-dimensional knapsack and vector packing](guides/families/multidim.md) — several capacities at once (`opt_knapsack_md_*`, `opt_pack_vector_*`)

## Examples — runnable and self-checking

[`examples/`](../examples/) holds one folder per family: a README and a
`synthetic_<family>_examples.sql` script that walks a business case from the
scalar call to the `_by` long form and the `_objectives_by` comparison. Each
script asserts its own results (feasibility, an independently proven optimum,
the weak member being worse), and `make check-docs` and CI run every script on
both DuckDB lines, so an example that stops being true fails the build.

## Theory — how it works behind the curtain

What the algorithms do, what they guarantee, and where they fail.

1. [How It Works](theory/01-how-it-works.md) — the family pattern and the design rules
2. [Packing and Knapsack](theory/02-packing-and-knapsack.md)
3. [Sequencing and Scheduling](theory/03-sequencing-and-scheduling.md)
4. [Selection: Assortment and Portfolio](theory/04-selection.md)
5. [Complexity and Limits](theory/05-complexity-and-limits.md)
6. [LP/MIP Families and the Result Certificate](theory/06-lp-mip-families.md) — HiGHS templates, constraint groups, shadow prices, `guarantee`/`bound`/`gap`, solver settings

## Reference

[API_REFERENCE.md](API_REFERENCE.md) — every function, generated from
`duckdb_functions()` of the built extension. Never hand-edited: the built
binary is the source of truth, so the reference cannot drift from the code.
