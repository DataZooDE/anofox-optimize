# LP/MIP Families and the Result Certificate

> Some decisions are coupled: one budget shared by many units, one oven shared
> by many items, one plant shared by many customers. A greedy rule that looks
> at one item at a time cannot see the coupling. These families solve the
> whole decision as one linear or mixed-integer program.

## Fixed templates, not a modelling language

The families `mckp_*`, `lotsize_*`, `transport_*`, `knapsack_md_*` and
`pack_vector_*` use [HiGHS](https://highs.dev) (v1.16.1, compiled into the
extension, no shared library). You never write a constraint. Each family
builds its own fixed **template** from its validated inputs:

| family | variables | constraint groups |
|---|---|---|
| `mckp_exact` (MIP path) | one binary per option | `one_option[unit]` (held hard), `budget[k]` |
| `lotsize_exact` | per item and period: production, setup (and a lot count with `lot_multiple`); per scenario: inventory (and backlog) | `balance[item,p…]` (held hard), `capacity[resource,p…]`, the lot rules `lot`, `setup`, `min_lot` |
| `transport_lp` / `_mip` | one flow per lane (plus one binary per lane with `single_source`) | `supply[i]`, `demand[j]`, `fill[j]`, `single_source[j]`; one LP per stage of the lexicographic objective |
| `knapsack_md_exact` | one binary per item | `capacity[d]`, one per dimension |
| `pack_vector_exact` | item-to-bin assignment, bin opened | `assign[i]`, `capacity[d,b]`, `open[b]`, `order[b]` |

Because the template is fixed, a description can state exactly what the model
is, and a search that swaps members changes the method and nothing else.

Only `src/solver/highs_model.cpp` includes HiGHS. Each call builds its own
solver object, so groups solved in parallel by DuckDB do not share state.

## Determinism

Every solve runs on **one thread with a fixed random seed**, with presolve on
and no output. The same input gives the same answer, with one exception: when a
solve hits `anofox_optimize_time_limit`, the answer is the best plan found at
that moment. It is labelled `'feasible'`, not `'exact'`, and can differ between
machines.

| setting | default | meaning |
|---|---|---|
| `anofox_optimize_time_limit` | 10 seconds (5 in DuckDB-Wasm) | seconds each LP/MIP solve may take, > 0 |
| `anofox_optimize_mip_gap` | 0 (prove optimality) | relative gap at which a MIP may stop, in [0, 1) |

```sql
SET anofox_optimize_time_limit = 2;
SET anofox_optimize_mip_gap = 0.01;   -- accept a plan within 1% of the bound
SELECT name, value FROM duckdb_settings() WHERE name LIKE 'anofox_optimize%' ORDER BY name;
```

A gap above 0 trades the proof for speed. The result then says `'feasible'` and
carries the bound and gap, so it does not pass for optimal.

## Feasibility is checked again after the solver

A solver works with a tolerance; this extension does not. Every plan is
re-checked with the same rule the heuristics obey: each budget, capacity or bin
summed **in item order, in doubles, with no tolerance**. A MIP plan that is over
by the solver's tolerance is cut off and re-solved (`mckp_exact`, up to 16
times) or repaired by moving or dropping items. A repaired plan is honest about
it: it is reported as `'heuristic'` or `'feasible'`, never `'exact'`.

## Infeasible instances name what to change

When no plan exists, no plan comes back: `status = 'infeasible'`, the plan
fields are NULL, and `violated` names a **constraint group** such as
`budget[2]` or `capacity[oven,p3]`. To find it, the model is solved again
with one non-negative slack per side of every row that may be violated,
minimizing the total slack. The group that needs the most slack is named. This
needs no IIS and is deterministic; ties go to the first group name.

Definitional rows (inventory balance, exactly one option per unit) are held
hard, so the explanation always points at a resource a planner can change: a
budget, a capacity, a supply. `transport_*` allows unmet demand, so it is never
infeasible.

## Shadow prices are LP duals

`mckp_*` returns a `shadow_price` per budget, `lotsize_*` a `capacity_dual` per
resource and period, and `transport_*` a `shadow_price` per source. All three
come from a **linear program**:

- `mckp`: the dual of the LP relaxation, the relaxation's value gained per
  extra unit of budget. The integer plan's marginal value can be 0 or much
  larger.
- `lotsize`: the dual of the LP with the setups fixed at the returned plan.
  With `lot_multiple` that LP fixes the lot counts as well, so the item's
  production cannot move; the dual is NULL in every period of a resource
  such an item uses rather than a 0 that would read as free capacity.
- `transport`: the stage duals, chained across the lexicographic objective.
  They hold for small changes; at a breakpoint the dual is one side's slope.

Read them as sensitivities of that LP, not as promises about the integer plan.

## The certificate

Every result of every family, these and the combinatorial ones, ends with
`guarantee, bound, gap`. Long forms carry them before `row_order`, and the
`_objectives_by` summaries add `bound`, `gap` and `proven_optimal`.

- `bound` is a proven bound on the family's **primary objective**, which each
  description names: an upper bound for maximizing families, a lower bound for
  minimizing ones. Here it comes from the LP relaxation or from the MIP's own
  bound.
- `gap = |objective - bound| / max(|objective|, 1)`.
- A heuristic answer that meets its bound is optimal, and is labelled
  `'exact'`. Under a lexicographic objective (`transport_*`) the bound is on
  the headline only, so a baseline is `'exact'` only when it matches the LP on
  every stage: pro-rata can meet the `fair_share` bound (gap 0) and still pay
  more freight, and stays `'heuristic'`.

| `guarantee` | claim |
|---|---|
| `exact` | proven optimal, or, with status `infeasible`, proven infeasible |
| `feasible` | a valid solver plan without an optimality proof: the solver stopped at its time limit or `anofox_optimize_mip_gap`, the plan was repaired after the solver (`mckp_exact`), or the plan does not meet the solver's own bound (`lotsize_exact` at extreme demand ratios); a time-limit answer can differ between machines; bound and gap when the solver has one (`transport_*` has none) |
| `heuristic` | a valid plan, optimality not proven; with status `infeasible`, only this member found no plan (`lotsize_*` reports this as status `not_found`; its `infeasible` is always `exact`) |
| `refused` | outside the member's documented limits: too large, or a feature it does not support (`transport_lp` with `single_source`); for the LP/MIP members also a solve that stopped (time limit, numerical failure) before it had any plan. Every other field is NULL, and `status` carries the reason where the result has one |

`'refused'` means the instance is outside the member's documented limits, or a
solve stopped before it had any plan (the time limit, or a numerical failure:
`transport_mip` with `single_source` on supplies around 1e9 makes every flow an
integer and can stall); `status` names the reason, and `best_of` still answers. `'exact'` is decided
by a purely relative comparison of the plan's objective with the solver's own
dual bound (HiGHS' tolerance, 1e-6 relative), never by the solver's status
alone, so it does not depend on the units of the values. See
[Complexity and Limits](05-complexity-and-limits.md) for each limit.

## Where the LP families are weak

- **Setups make the LP relaxation weak.** A lot-sizing LP can switch on a
  fraction of a setup, so its bound sits well below the true cost, and
  `silver_meal_capacitated`'s gap overstates how far it is from optimal.
- **The vector-packing bound ignores how dimensions interact.**
  `pack_vector_exact` can spend the whole time limit trying to prove a bound
  that no packing reaches.
- **Scenarios grow the model.** A two-stage lot-sizing plan is optimal for the
  sample of scenarios given, not for the distribution they came from, and each
  scenario adds a copy of the inventory variables.
- **Whole units are a real restriction.** `transport_mip` cannot split 10 units
  2.5 ways; a sink with demand 0.5 gets nothing.
