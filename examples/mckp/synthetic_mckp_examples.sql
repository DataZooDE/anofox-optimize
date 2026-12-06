-- ============================================================================
-- Multiple-Choice Knapsack Examples - Synthetic Data
-- ============================================================================
-- Business case: a marketing-mix budget. Fifteen regions each take exactly one
-- spend level (0, 1, 2 or 3 steps) under one marketing budget of 100 kEUR. The
-- response is S-shaped, which is where the classical greedy goes wrong. A
-- second case allocates one lever per warehouse under TWO budgets at once:
-- cash and headcount.
--
-- Every optimum below is proven in plain SQL (a recursive-CTE dynamic program,
-- and an enumeration of all 3^6 plans), never by trusting opt_mckp_exact.
-- A query whose row is made only of booleans is a check: every column must be
-- true.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/mckp/synthetic_mckp_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'MULTIPLE-CHOICE KNAPSACK EXAMPLES - one option per unit, shared budgets'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The data - fifteen regions, four spend levels each
-- ============================================================================
-- Level l costs l steps of a regional step size (5-10 kEUR). Lift follows an
-- S-curve: the first step buys 1 unit of a region's response, the second 3
-- more, the third 1 more. Level 0 (spend nothing) is an explicit option: the
-- family picks EXACTLY one option per unit, so "do nothing" must be listed.

.print ''
.print '>>> SECTION 1: Marketing mix - 15 regions x 4 spend levels, budget 100 kEUR'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE marketing_mix AS
SELECT r AS region, l AS level,
       (l * (5 + (r * 3) % 6))::DOUBLE AS spend_keur,
       ((2 + (r * 7) % 9) * [0, 1, 4, 5][l + 1])::DOUBLE AS lift
FROM range(1, 16) a(r), range(0, 4) b(l);

SELECT region, list(spend_keur ORDER BY level) AS spend_by_level, list(lift ORDER BY level) AS lift_by_level
FROM marketing_mix WHERE region <= 4 GROUP BY region ORDER BY region;

-- ============================================================================
-- SECTION 2: The optimum, proven independently
-- ============================================================================
-- A recursive-CTE dynamic program over the regions: best[c + 1] is the most
-- lift for a spend of at most c kEUR over the regions so far. It shares no code
-- with the extension.

.print ''
.print '>>> SECTION 2: Optimum by a recursive-CTE dynamic program (no extension call)'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE mix_optimum AS
WITH RECURSIVE o AS (
    SELECT region, list(spend_keur::BIGINT ORDER BY level) AS s, list(lift ORDER BY level) AS v
    FROM marketing_mix GROUP BY region),
dp(r, best) AS (
    SELECT 0, [0.0::DOUBLE FOR c IN range(0, 101)]
    UNION ALL
    SELECT dp.r + 1,
           [list_max([CASE WHEN c >= o.s[i] THEN dp.best[c - o.s[i] + 1] + o.v[i] END FOR i IN range(1, 5)])
            FOR c IN range(0, 101)]
    FROM dp JOIN o ON o.region = dp.r + 1
    WHERE dp.r < 15)
SELECT best[101] AS optimum FROM dp WHERE r = 15;

SELECT optimum AS dp_optimum_lift FROM mix_optimum;

SELECT optimum = 264.0 AS dp_optimum_is_264 FROM mix_optimum;

-- ============================================================================
-- SECTION 3: Scalar calls - every member on the same arrays
-- ============================================================================
-- One list entry per option: unit[i], value[i], cost[i] (one entry per budget).
-- Swapping the member changes the method and nothing else.

.print ''
.print '>>> SECTION 3: Scalar member calls (greedy_incremental, lp_rounding, exact, best_of)'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE mix_solved AS
WITH l AS (SELECT list(region ORDER BY region, level) AS u, list(lift ORDER BY region, level) AS v,
                  list([spend_keur] ORDER BY region, level) AS c,
                  list(spend_keur ORDER BY region, level) AS s FROM marketing_mix)
SELECT m AS member, s, u,
       CASE m WHEN 'greedy_incremental' THEN opt_mckp_greedy_incremental(u, v, c, [100.0])
              WHEN 'lp_rounding'        THEN opt_mckp_lp_rounding(u, v, c, [100.0])
              WHEN 'exact'              THEN opt_mckp_exact(u, v, c, [100.0])
              ELSE                           opt_mckp_best_of(u, v, c, [100.0]) END AS r
FROM l, (VALUES ('greedy_incremental'), ('lp_rounding'), ('exact'), ('best_of')) t(m);

SELECT member, r.total_value AS lift, r.total_cost[1] AS spend_keur, r.status, r.guarantee,
       r.bound, round(r.gap, 4) AS gap, r.shadow_price[1] AS lp_dual_per_keur
FROM mix_solved ORDER BY r.total_value, member;

.print ''
.print 'Feasibility: one level per region; spend, summed in option order (list_sum), <= 100'

SELECT
    bool_and(len(r.chosen) = 60)                                                       AS one_flag_per_option,
    bool_and(len(list_distinct([u[i] FOR i IN range(1, 61) IF r.chosen[i]])) = 15
             AND len([x FOR x IN r.chosen IF x]) = 15)                                 AS exactly_one_level_per_region,
    bool_and(list_sum([s[i] FOR i IN range(1, 61) IF r.chosen[i]]) <= 100.0)          AS every_plan_within_budget,
    bool_and(list_sum([s[i] FOR i IN range(1, 61) IF r.chosen[i]]) = r.total_cost[1]) AS total_cost_is_the_ordered_sum,
    bool_and(r.status <> 'infeasible')                                                 AS no_member_reports_infeasible
FROM mix_solved;

.print ''
.print 'Spread: the exact members hit the DP optimum; the weak greedy is >= 5% short'

SELECT
    (SELECT r.total_value FROM mix_solved WHERE member = 'exact')   = optimum AS exact_matches_dp_optimum,
    (SELECT r.total_value FROM mix_solved WHERE member = 'best_of') = optimum AS best_of_matches_dp_optimum,
    (SELECT r.total_value FROM mix_solved WHERE member = 'greedy_incremental') <= 0.95 * optimum
                                                                              AS greedy_incremental_at_least_5pct_short,
    (SELECT r.total_value FROM mix_solved WHERE member = 'greedy_incremental') = 242.0
                                                                              AS greedy_incremental_lift_is_242,
    (SELECT r.total_cost[1] FROM mix_solved WHERE member = 'greedy_incremental') < 90.0
                                                                              AS greedy_leaves_budget_idle,
    (SELECT max(r.total_value) FROM mix_solved) = optimum                     AS no_member_beats_the_optimum
FROM mix_optimum;

-- ============================================================================
-- SECTION 4: Reading the certificate (guarantee, bound, gap)
-- ============================================================================
-- 'exact' is a proof: objective = bound, gap = 0. 'heuristic' carries the LP
-- relaxation as an UPPER bound (this family maximizes), so the bound can never
-- be below the true optimum, and gap = |objective - bound| / max(|objective|, 1).

.print ''
.print '>>> SECTION 4: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT
    bool_and(r.gap = 0 AND r.bound = r.total_value AND r.status = 'optimal')
        FILTER (WHERE r.guarantee = 'exact')                                       AS exact_means_gap_zero_and_value_equals_bound,
    bool_and(r.guarantee = 'exact') FILTER (WHERE member IN ('exact', 'best_of')) AS exact_and_best_of_claim_exact,
    bool_and(r.guarantee = 'heuristic' AND r.bound >= optimum)
        FILTER (WHERE member IN ('greedy_incremental', 'lp_rounding'))             AS heuristic_bound_is_a_valid_upper_bound,
    bool_and(abs(r.gap - abs(r.total_value - r.bound) / greatest(abs(r.total_value), 1)) < 1e-12)
                                                                                   AS gap_is_relative_distance_to_bound
FROM mix_solved, mix_optimum;

-- ============================================================================
-- SECTION 5: The shadow price - an LP-relaxation dual, not the plan's margin
-- ============================================================================
-- shadow_price[k] is the dual of budget k in the LP RELAXATION: how much the
-- relaxation's value rises per extra kEUR. It is the same for every member.
-- Recheck it by its definition: the LP bound a heuristic reports at budget 101
-- minus the one at budget 100. The integer plan's own marginal value can differ:
-- re-solve with the bigger budget before acting on it.

.print ''
.print '>>> SECTION 5: Shadow price = LP-relaxation dual of the budget'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE mix_budget_sweep AS
WITH l AS (SELECT list(region ORDER BY region, level) AS u, list(lift ORDER BY region, level) AS v,
                  list([spend_keur] ORDER BY region, level) AS c FROM marketing_mix)
SELECT b AS budget_keur,
       opt_mckp_greedy_incremental(u, v, c, [b::DOUBLE]).bound AS lp_bound,
       opt_mckp_exact(u, v, c, [b::DOUBLE]).total_value        AS integer_optimum,
       opt_mckp_exact(u, v, c, [b::DOUBLE]).shadow_price[1]     AS lp_dual
FROM l, range(98, 103) t(b);

SELECT * FROM mix_budget_sweep ORDER BY budget_keur;

SELECT
    (SELECT lp_bound FROM mix_budget_sweep WHERE budget_keur = 101)
      - (SELECT lp_bound FROM mix_budget_sweep WHERE budget_keur = 100)
      = (SELECT r.shadow_price[1] FROM mix_solved WHERE member = 'exact')    AS shadow_price_equals_lp_bound_step,
    (SELECT count(DISTINCT r.shadow_price[1]) FROM mix_solved) = 1             AS shadow_price_same_for_every_member,
    (SELECT integer_optimum FROM mix_budget_sweep WHERE budget_keur = 101)
      - (SELECT integer_optimum FROM mix_budget_sweep WHERE budget_keur = 100)
      <> (SELECT r.shadow_price[1] FROM mix_solved WHERE member = 'exact')   AS integer_margin_differs_from_lp_dual;

-- ============================================================================
-- SECTION 6: Two budgets - cash and headcount
-- ============================================================================
-- Six warehouses each take one lever: none, automation (cash, no people) or
-- extra staffing (little cash, one head or more). Budgets: 90 kEUR, 6 heads.
-- One cost entry per budget, in budget order.

.print ''
.print '>>> SECTION 6: Cash and headcount - 6 warehouses x 3 levers, budgets [90, 6]'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE warehouse_levers AS
SELECT u AS warehouse, o AS lever, ['none', 'automation', 'staffing'][o + 1] AS lever_name,
       [0, 20 + (u * 13) % 17, 2 + (u * 5) % 4][o + 1]::DOUBLE AS cash,
       [0, 0, 1 + (u * 3) % 3][o + 1]::DOUBLE AS heads,
       [0, 30 + (u * 11) % 23, 18 + (u * 7) % 19][o + 1]::DOUBLE AS saving
FROM range(0, 6) a(u), range(0, 3) b(o);

-- All 3^6 = 729 plans: plan p takes lever (p // 3^u) % 3 at warehouse u. The
-- budgets are checked with list_sum in warehouse order.
CREATE OR REPLACE TABLE lever_plans AS
SELECT p, list_sum(list(saving ORDER BY warehouse)) AS saving,
       list_sum(list(cash ORDER BY warehouse)) AS cash, list_sum(list(heads ORDER BY warehouse)) AS heads
FROM range(0, 729) t(p), warehouse_levers WHERE lever = (p // (3 ** warehouse)::BIGINT) % 3 GROUP BY p;

SELECT count(*) AS plans_enumerated, count(*) FILTER (WHERE cash <= 90 AND heads <= 6) AS plans_that_fit,
       max(saving) FILTER (WHERE cash <= 90 AND heads <= 6) AS enumerated_optimum
FROM lever_plans;

SELECT count(*) = 729 AND max(saving) FILTER (WHERE cash <= 90 AND heads <= 6) = 220.0
       AS enumeration_optimum_is_220
FROM lever_plans;

CREATE OR REPLACE TABLE levers_solved AS
WITH l AS (SELECT list(warehouse ORDER BY warehouse, lever) AS u, list(saving ORDER BY warehouse, lever) AS v,
                  list([cash, heads] ORDER BY warehouse, lever) AS c,
                  list(cash ORDER BY warehouse, lever) AS cs, list(heads ORDER BY warehouse, lever) AS hs
           FROM warehouse_levers)
SELECT m AS member, u, cs, hs,
       CASE m WHEN 'greedy_incremental' THEN opt_mckp_greedy_incremental(u, v, c, [90.0, 6.0])
              WHEN 'lp_rounding'        THEN opt_mckp_lp_rounding(u, v, c, [90.0, 6.0])
              WHEN 'exact'              THEN opt_mckp_exact(u, v, c, [90.0, 6.0])
              ELSE                           opt_mckp_best_of(u, v, c, [90.0, 6.0]) END AS r
FROM l, (VALUES ('greedy_incremental'), ('lp_rounding'), ('exact'), ('best_of')) t(m);

SELECT member, r.total_value AS saving, r.total_cost AS cash_and_heads, r.guarantee, r.bound,
       round(r.gap, 4) AS gap, r.shadow_price AS lp_dual_per_budget
FROM levers_solved ORDER BY r.total_value, member;

SELECT
    bool_and(len([x FOR x IN r.chosen IF x]) = 6
             AND len(list_distinct([u[i] FOR i IN range(1, 19) IF r.chosen[i]])) = 6) AS exactly_one_lever_per_warehouse,
    bool_and(list_sum([cs[i] FOR i IN range(1, 19) IF r.chosen[i]]) <= 90.0)   AS every_plan_within_cash,
    bool_and(list_sum([hs[i] FOR i IN range(1, 19) IF r.chosen[i]]) <= 6.0)    AS every_plan_within_heads,
    bool_and(r.total_cost = [list_sum([cs[i] FOR i IN range(1, 19) IF r.chosen[i]]),
                             list_sum([hs[i] FOR i IN range(1, 19) IF r.chosen[i]])])
                                                                                  AS total_cost_is_ordered_sum_per_budget,
    bool_and(r.total_value = 220.0 AND r.guarantee = 'exact' AND r.gap = 0)
        FILTER (WHERE member IN ('exact', 'best_of'))                            AS exact_matches_enumerated_optimum,
    bool_and(r.total_value <= 0.95 * 220.0) FILTER (WHERE member = 'greedy_incremental')
                                                                                  AS greedy_incremental_at_least_5pct_short,
    bool_and(r.bound >= 220.0 AND r.guarantee = 'heuristic')
        FILTER (WHERE member IN ('greedy_incremental', 'lp_rounding'))           AS heuristic_bound_at_or_above_optimum,
    bool_and(len(r.shadow_price) = 2 AND r.shadow_price[1] >= 0 AND r.shadow_price[2] >= 0)
                                                                                  AS one_nonnegative_dual_per_budget
FROM levers_solved;

-- ============================================================================
-- SECTION 7: From a table - opt_mckp_by (one row per option)
-- ============================================================================
-- cost_col is one column name per budget, in budget order. WHERE selected is
-- the plan. The default algorithm is best_of.

.print ''
.print '>>> SECTION 7: Long form with opt_mckp_by'
.print '-----------------------------------------------------------------------------'

SELECT model_id, sum(value) FILTER (WHERE selected) AS saving,
       list(unit || ':' || option ORDER BY unit) FILTER (WHERE selected) AS plan_warehouse_lever
FROM opt_mckp_by('warehouse_levers', 'warehouse', 'lever', 'saving', ['cash', 'heads'], budget := [90, 6],
                 algorithms := ['greedy_incremental', 'best_of'])
GROUP BY model_id ORDER BY model_id;

CREATE OR REPLACE TABLE mix_long AS
SELECT * FROM opt_mckp_by('marketing_mix', 'region', 'level', 'lift', 'spend_keur', budget := 100,
                          algorithms := ['greedy_incremental', 'lp_rounding', 'exact', 'best_of']);

SELECT bool_and(ok) AS long_form_one_level_per_region_every_member
FROM (SELECT model_id, unit, count(*) FILTER (WHERE selected) = 1 AS ok FROM mix_long GROUP BY ALL);

SELECT
    bool_and(fits)  AS long_form_every_member_within_budget,
    bool_and(lift = optimum) FILTER (WHERE model_id IN ('exact', 'best_of')) AS long_form_exact_matches_dp
FROM (SELECT model_id,
             list_sum(list(cost[1] ORDER BY unit, option) FILTER (WHERE selected)) <= 100 AS fits,
             sum(value) FILTER (WHERE selected) AS lift
      FROM mix_long GROUP BY model_id), mix_optimum;

SELECT (SELECT sum(value) FILTER (WHERE selected) FROM opt_mckp_by('marketing_mix', 'region', 'level', 'lift',
                                                                   'spend_keur', budget := 100))
       = (SELECT optimum FROM mix_optimum) AS default_algorithm_best_of_reaches_dp;

-- ============================================================================
-- SECTION 8: Comparing members - opt_mckp_objectives_by
-- ============================================================================
-- One row per (member, metric): total_value, total_cost[k], shadow_price[k],
-- units, bound, gap and proven_optimal.

.print ''
.print '>>> SECTION 8: All members side by side with opt_mckp_objectives_by'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE mix_objectives AS
SELECT * FROM opt_mckp_objectives_by('marketing_mix', 'region', 'level', 'lift', 'spend_keur', budget := 100,
                                     algorithms := ['greedy_incremental', 'lp_rounding', 'exact', 'best_of']);

PIVOT (SELECT model_id, metric, value FROM mix_objectives
       WHERE metric IN ('total_value', 'total_cost[1]', 'bound', 'gap', 'proven_optimal'))
ON metric USING any_value(value) ORDER BY model_id;

SELECT
    max(value) FILTER (WHERE model_id = 'exact' AND metric = 'total_value') = (SELECT optimum FROM mix_optimum)  AS objectives_exact_value_is_dp_optimum,
    max(value) FILTER (WHERE model_id = 'exact' AND metric = 'proven_optimal') = 1      AS objectives_exact_is_proven,
    max(value) FILTER (WHERE model_id = 'greedy_incremental' AND metric = 'proven_optimal') = 0
                                                                                         AS objectives_greedy_not_proven,
    max(value) FILTER (WHERE model_id = 'greedy_incremental' AND metric = 'total_value') < (SELECT optimum FROM mix_optimum)
                                                                                         AS objectives_greedy_below_optimum,
    max(value) FILTER (WHERE metric = 'total_cost[1]') <= 100                           AS objectives_costs_within_budget
FROM mix_objectives;

-- ============================================================================
-- SECTION 9: Infeasible budgets - no plan, and the budget to raise
-- ============================================================================
-- Three regions whose cheapest level costs 5 each: 15 > 12. Every member says
-- 'infeasible', returns no plan and names the budget.

.print ''
.print '>>> SECTION 9: Infeasible budget'
.print '-----------------------------------------------------------------------------'

SELECT bool_and(r.status = 'infeasible' AND r.violated = 'budget[1]' AND r.chosen IS NULL AND r.total_value IS NULL)
       AS infeasible_budget_returns_no_plan_every_member
FROM (SELECT opt_mckp_greedy_incremental([1, 1, 2, 2, 3, 3], [1.0, 2.0, 1.0, 2.0, 1.0, 2.0],
                                         [[5.0], [9.0], [5.0], [9.0], [5.0], [9.0]], [12.0]) AS r
      UNION ALL SELECT opt_mckp_lp_rounding([1, 1, 2, 2, 3, 3], [1.0, 2.0, 1.0, 2.0, 1.0, 2.0],
                                            [[5.0], [9.0], [5.0], [9.0], [5.0], [9.0]], [12.0])
      UNION ALL SELECT opt_mckp_exact([1, 1, 2, 2, 3, 3], [1.0, 2.0, 1.0, 2.0, 1.0, 2.0],
                                      [[5.0], [9.0], [5.0], [9.0], [5.0], [9.0]], [12.0])
      UNION ALL SELECT opt_mckp_best_of([1, 1, 2, 2, 3, 3], [1.0, 2.0, 1.0, 2.0, 1.0, 2.0],
                                        [[5.0], [9.0], [5.0], [9.0], [5.0], [9.0]], [12.0]));

-- ============================================================================
-- SECTION 10: lp_rounding is a heuristic, not exact in disguise
-- ============================================================================
-- It reaches the optimum on both instances above, but not everywhere. Three
-- campaigns, off or on: A costs 6 for 1, B 6 for 2, C 9 for 2; budget 13.
-- Rounding the LP takes B and C (15 > 13); the repair judges a downgrade by the
-- overrun it removes (2 either way) rather than the budget it frees, drops B,
-- and nothing else fits beside C. All 8 plans are enumerated: A + B gives 3.

.print ''
.print '>>> SECTION 10: Where lp_rounding falls short'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE three_camps AS
SELECT (SELECT max(list_sum([[1.0, 2.0, 2.0][k + 1] FOR k IN range(3) IF (p >> k) & 1 = 1]))
               FILTER (WHERE list_sum([[6.0, 6.0, 9.0][k + 1] FOR k IN range(3) IF (p >> k) & 1 = 1]) <= 13.0)
        FROM range(0, 8) t(p)) AS optimum,
       opt_mckp_lp_rounding([1, 1, 2, 2, 3, 3], [0.0, 1.0, 0.0, 2.0, 0.0, 2.0],
                            [[0.0], [6.0], [0.0], [6.0], [0.0], [9.0]], [13.0]) AS lr,
       opt_mckp_exact([1, 1, 2, 2, 3, 3], [0.0, 1.0, 0.0, 2.0, 0.0, 2.0],
                      [[0.0], [6.0], [0.0], [6.0], [0.0], [9.0]], [13.0]) AS ex;

SELECT optimum, lr.total_value AS lp_rounding, ex.total_value AS exact FROM three_camps;

SELECT optimum = 3.0                                              AS enumerated_optimum_is_3,
       ex.total_value = optimum AND ex.guarantee = 'exact'        AS exact_finds_it,
       lr.total_value = 2.0 AND lr.guarantee = 'heuristic' AND lr.gap > 0
                                                                  AS lp_rounding_stops_at_2_and_says_heuristic,
       list_sum([[0.0, 6.0, 0.0, 6.0, 0.0, 9.0][i] FOR i IN range(1, 7) IF lr.chosen[i]]) <= 13.0
                                                                  AS lp_rounding_plan_fits
FROM three_camps;

.print ''
.print '============================================================================='
.print 'MCKP EXAMPLES COMPLETE'
.print '============================================================================='
