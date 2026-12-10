-- ============================================================================
-- Certificate Examples - Synthetic Data
-- ============================================================================
-- Every result of anofox-optimize ends with a certificate: guarantee, bound,
-- gap. This script shows what each guarantee value claims, and checks each
-- claim against an optimum proven independently in SQL:
--
--   exact      proven optimal (gap 0, objective = bound), or proven infeasible
--   feasible   a MIP stopped early (time limit or mip_gap): valid plan, proven gap
--   heuristic  valid plan, no proof; bound is still a valid bound
--   refused    outside the member's documented limits: every plan field NULL
--
-- Business cases: pallet loading (minimize pallets, bound is a LOWER bound),
-- van and truck loading (maximize value, bound is an UPPER bound), a courier
-- knapsack under the DP memory budget, two exact solvers asked for more than
-- their documented limits, a marketing budget below the cheapest plan, and a
-- holiday order the oven cannot bake in time.
--
-- Every query whose result row is made only of booleans is a CHECK: the
-- example fails if any of its columns is false.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/certificates/synthetic_certificates_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'CERTIFICATE EXAMPLES - guarantee, bound, gap'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The settings that shape a certificate
-- ============================================================================

.print ''
.print '>>> SECTION 1: Settings'
.print '-----------------------------------------------------------------------------'

SELECT name, value FROM duckdb_settings() WHERE name LIKE 'anofox_optimize%' ORDER BY name;

SET anofox_optimize_time_limit = 2.5;
SET anofox_optimize_mip_gap = 0.01;
SET anofox_optimize_knapsack_max_memory = '64MB';

SELECT current_setting('anofox_optimize_time_limit') = 2.5 AS time_limit_set,
       current_setting('anofox_optimize_mip_gap') = 0.01 AS mip_gap_set,
       current_setting('anofox_optimize_knapsack_max_memory') = '64MB' AS knapsack_memory_set;

RESET anofox_optimize_time_limit;
RESET anofox_optimize_mip_gap;
RESET anofox_optimize_knapsack_max_memory;

-- Defaults: 10 s (5 s in DuckDB-Wasm), gap 0 = prove optimality, 512MB (64MB in Wasm).
SELECT current_setting('anofox_optimize_time_limit') IN (10.0, 5.0) AS time_limit_default,
       current_setting('anofox_optimize_mip_gap') = 0.0 AS mip_gap_default_proves_optimality,
       current_setting('anofox_optimize_knapsack_max_memory') IN ('512MB', '64MB') AS knapsack_memory_default;

-- ============================================================================
-- SECTION 2: A minimization - pallets (bound is a LOWER bound)
-- ============================================================================
-- 20 pallets of capacity 1000, each filled exactly by three cartons in
-- (250, 500). Total 20000, so the L1 bound is 20 and the hidden plan meets
-- it: the optimum is 20, proven without the extension.

.print ''
.print '>>> SECTION 2: Pallets - exact vs heuristic on a minimization'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE triplets AS
WITH p AS (SELECT p, 400 + (p * 37) % 91 AS a FROM range(0, 20) t(p)),
     t AS (SELECT p, a, (1000 - a) // 2 + (p * 7) % 5 AS x FROM p)
SELECT p AS pallet, unnest([a, x, 1000 - a - x])::DOUBLE AS size FROM t;

CREATE OR REPLACE TABLE boxes AS
SELECT row_number() OVER (ORDER BY hash(pallet * 1000 + size), pallet, size) AS box, size FROM triplets;

SELECT (SELECT ceil(sum(size) / 1000.0) = 20 FROM boxes) AS l1_bound_is_20,
       (SELECT bool_and(load = 1000.0) FROM (SELECT pallet, list_sum(list(size ORDER BY size)) AS load
                                              FROM triplets GROUP BY pallet)) AS hidden_plan_fills_20_pallets;

CREATE OR REPLACE TABLE pallet_claims AS
PIVOT (FROM opt_pack_objectives_by('boxes', 'box', 'size', 1000.0,
           algorithms := ['next_fit', 'first_fit_decreasing', 'local_search', 'bin_completion', 'best_of']))
ON metric USING any_value(value) GROUP BY model_id;

SELECT model_id, bins_used, bound, round(gap, 4) AS gap, proven_optimal FROM pallet_claims ORDER BY bins_used, model_id;

-- exact => bins_used = bound = optimum and gap 0. heuristic => bound is a
-- valid LOWER bound (at most the optimum) and gap = (bins - bound) / bins.
SELECT bool_and(bins_used = bound AND bound = 20 AND gap = 0) FILTER (WHERE proven_optimal = 1.0) AS exact_means_bins_equal_bound_equal_optimum,
       bool_and(bound <= 20 AND bins_used > bound AND abs(gap - (bins_used - bound) / bins_used) < 1e-12)
           FILTER (WHERE proven_optimal = 0.0) AS heuristic_bound_is_valid_lower_bound,
       count(*) FILTER (WHERE proven_optimal = 1.0) = 2 AS bin_completion_and_best_of_proven,
       max(bins_used) FILTER (WHERE model_id = 'next_fit') >= 24 AS next_fit_far_from_optimum
FROM pallet_claims;

-- The long form repeats the certificate on every row.
SELECT DISTINCT model_id, guarantee, bound, round(gap, 4) AS gap
FROM opt_pack_by('boxes', 'box', 'size', 1000.0, algorithms := ['next_fit', 'bin_completion']) ORDER BY model_id;

-- ============================================================================
-- SECTION 3: A maximization - van loading (bound is an UPPER bound)
-- ============================================================================

.print ''
.print '>>> SECTION 3: Van loading - exact vs heuristic on a maximization'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE crates AS SELECT * FROM (VALUES
    (0, 11.0, 2.0), (1, 27.0, 19.0), (2, 18.0, 10.0), (3, 18.0, 10.0), (4, 2.0, 7.0)) t(k, val, kg);

-- The optimum by trying all 32 subsets, weights summed in crate order.
CREATE OR REPLACE TABLE crates_optimum AS
SELECT max(tv) AS optimum FROM (SELECT mask, list_sum(list(val ORDER BY k)) AS tv, list_sum(list(kg ORDER BY k)) AS tw
                                FROM crates, range(0, 32) m(mask) WHERE (mask >> k) & 1 = 1 GROUP BY mask)
WHERE tw <= 20.0;

CREATE OR REPLACE TABLE crate_claims AS
PIVOT (FROM opt_knapsack_objectives_by('crates', 'k', 'val', 'kg', 20.0,
           algorithms := ['greedy_value', 'greedy_ratio', 'best_of']))
ON metric USING any_value(value) GROUP BY model_id;

SELECT model_id, total_value, bound, round(gap, 4) AS gap, proven_optimal FROM crate_claims ORDER BY total_value, model_id;

SELECT bool_and(total_value = bound AND bound = optimum AND gap = 0) FILTER (WHERE proven_optimal = 1.0)
           AS exact_means_value_equals_bound_equals_optimum,
       bool_and(bound >= optimum AND total_value < optimum) FILTER (WHERE proven_optimal = 0.0)
           AS heuristic_bound_is_valid_upper_bound,
       bool_and(abs(gap - (bound - total_value) / greatest(abs(total_value), 1)) < 1e-12) AS gap_formula_holds,
       bool_and(bound >= total_value) AS bound_is_on_the_right_side,
       max(proven_optimal) FILTER (WHERE model_id = 'best_of') = 1.0 AS best_of_proven_here
FROM crate_claims, crates_optimum;

-- ============================================================================
-- SECTION 4: anofox_optimize_knapsack_max_memory - exact becomes heuristic
-- ============================================================================
-- 3000 parcels for one courier van, whole kilograms, payload 15000 kg.
-- The DP table is 3000 * 15001 cells (under the 50 million cell limit), about
-- 5.7 MB: within the default budget, not within 1MB.

.print ''
.print '>>> SECTION 4: The knapsack DP memory budget'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE parcels AS
SELECT i AS parcel, (1 + hash(i) % 999)::DOUBLE AS kg,
       (5 + hash(i + 100000) % 50 + ((1 + hash(i) % 999) // 20))::DOUBLE AS revenue
FROM range(0, 3000) r(i);

-- The Dantzig bound, recomputed with window sums. Revenues are whole numbers,
-- so floor(Dantzig) is ALSO an upper bound on any selection's revenue.
CREATE OR REPLACE TABLE parcels_dantzig AS
WITH o AS (SELECT revenue, kg, sum(kg) OVER (ORDER BY revenue / kg DESC, parcel ROWS UNBOUNDED PRECEDING) AS cum
           FROM parcels WHERE kg <= 15000 AND revenue > 0)
SELECT sum(CASE WHEN cum <= 15000 THEN revenue
                WHEN cum - kg < 15000 THEN revenue * (15000 - (cum - kg)) / kg
                ELSE 0 END) AS dantzig FROM o;

CREATE OR REPLACE TABLE parcel_lists AS
SELECT list(revenue ORDER BY parcel) AS v, list(kg ORDER BY parcel) AS w FROM parcels;

CREATE OR REPLACE TABLE van_default AS SELECT opt_knapsack_best_of(v, w, 15000.0) AS r FROM parcel_lists;

SET anofox_optimize_knapsack_max_memory = '1MB';
CREATE OR REPLACE TABLE van_1mb AS
SELECT opt_knapsack_best_of(v, w, 15000.0) AS r, opt_knapsack_greedy_value(v, w, 15000.0) AS gv FROM parcel_lists;
CREATE OR REPLACE TABLE van_1mb_summary AS
FROM opt_knapsack_objectives_by('parcels', 'parcel', 'revenue', 'kg', 15000.0) WHERE metric = 'proven_optimal';
RESET anofox_optimize_knapsack_max_memory;

SELECT 'default 512MB' AS budget, r.total_value, r.guarantee, round(r.bound, 3) AS bound, round(r.gap, 6) AS gap FROM van_default
UNION ALL SELECT '1MB', r.total_value, r.guarantee, round(r.bound, 3), round(r.gap, 6) FROM van_1mb;

-- Independent proof for the default run: the selection fits (item-order
-- list_sum) and its revenue reaches floor(Dantzig), which no selection can beat.
SELECT d.r.guarantee = 'exact' AND d.r.gap = 0 AND d.r.bound = d.r.total_value AS default_budget_is_exact,
       d.r.total_value = floor(dantzig) AS exact_value_meets_floor_of_dantzig,
       list_sum([w[i] FOR i IN range(1, 3001) IF d.r.selected[i]]) <= 15000.0 AS exact_selection_fits
FROM van_default d, parcels_dantzig, parcel_lists;

-- Under 1MB the DP does not run: the best greedy answer, labelled heuristic,
-- with the Dantzig bound (>= the value), and a measurably lower revenue.
SELECT m.r.guarantee = 'heuristic' AS tiny_budget_says_heuristic,
       abs(m.r.bound - dantzig) <= 1e-9 * dantzig AS bound_is_sql_dantzig_bound,
       m.r.bound >= m.r.total_value AND m.r.gap > 0 AS bound_above_value_and_gap_positive,
       m.r.total_value < d.r.total_value AS heuristic_below_proven_optimum,
       list_sum([w[i] FOR i IN range(1, 3001) IF m.r.selected[i]]) <= 15000.0 AS heuristic_selection_fits,
       m.gv.total_value < m.r.total_value AS greedy_value_weaker_still,
       (SELECT value FROM van_1mb_summary) = 0.0 AS objectives_by_reports_not_proven
FROM van_1mb m, van_default d, parcels_dantzig, parcel_lists;

-- The same parcels in TONNES (kg / 1000, payload 15.0): the DP fills the
-- payload in 0.001 units, but those weights summed in doubles go over 15.0,
-- so its answer is repaired and labelled heuristic. Units matter.
CREATE OR REPLACE TABLE van_tonnes AS
SELECT opt_knapsack_best_of(v, [x / 1000 FOR x IN w], 15.0) AS r, [x / 1000 FOR x IN w] AS wt FROM parcel_lists;

SELECT r.total_value, r.total_weight, r.guarantee, round(r.bound, 3) AS bound FROM van_tonnes;

SELECT r.guarantee = 'heuristic' AS tonnes_answer_is_heuristic,
       r.total_value <= (SELECT r.total_value FROM van_default) AS tonnes_never_beats_proven_optimum,
       list_sum([wt[i] FOR i IN range(1, 3001) IF r.selected[i]]) <= 15.0 AS tonnes_selection_fits_in_doubles
FROM van_tonnes;

-- ============================================================================
-- SECTION 5: 'feasible' - a MIP stopped at anofox_optimize_mip_gap
-- ============================================================================
-- The truck (1000 kg, 20 m3, 14 consignments) has an enumerated optimum of
-- 1677. With a 50% MIP gap the solver may stop early: the answer is then
-- 'feasible', a valid load with the solver's proven bound.

.print ''
.print '>>> SECTION 5: mip_gap and the feasible guarantee'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE consignments AS SELECT * FROM (VALUES
(1, 264, 270, 1), (2, 375, 340, 3), (3, 513, 260, 9), (4, 738, 90, 12), (5, 570, 360, 9),
(6, 407, 330, 5), (7, 564, 100, 9), (8, 488, 50, 11), (9, 240, 250, 2), (10, 532, 410, 3),
(11, 479, 300, 8), (12, 439, 360, 9), (13, 578, 50, 10), (14, 469, 60, 10)
) t(item, value, kg, m3);

CREATE OR REPLACE TABLE truck_optimum AS
SELECT max(v) AS optimum FROM (
  SELECT mask, list_sum(list(value::DOUBLE ORDER BY item)) AS v, list_sum(list(kg::DOUBLE ORDER BY item)) AS w1,
         list_sum(list(m3::DOUBLE ORDER BY item)) AS w2
  FROM range(1, 16384) m(mask), consignments WHERE (mask >> (item - 1)) & 1 = 1 GROUP BY mask)
WHERE w1 <= 1000 AND w2 <= 20;

CREATE OR REPLACE TABLE truck_lists AS
SELECT list(value::DOUBLE ORDER BY item) AS v, list([kg, m3]::DOUBLE[] ORDER BY item) AS w, [1000.0, 20.0] AS cap
FROM consignments;

CREATE OR REPLACE TABLE truck_proven AS SELECT opt_knapsack_md_exact(v, w, cap) AS r, w FROM truck_lists;
SET anofox_optimize_mip_gap = 0.5;
CREATE OR REPLACE TABLE truck_loose AS SELECT opt_knapsack_md_exact(v, w, cap) AS r, w FROM truck_lists;
RESET anofox_optimize_mip_gap;

SELECT 'mip_gap 0' AS setting, r.total_value, r.guarantee, r.bound, round(r.gap, 4) AS gap FROM truck_proven
UNION ALL SELECT 'mip_gap 0.5', r.total_value, r.guarantee, r.bound, round(r.gap, 4) FROM truck_loose;

-- gap 0: exact and equal to the enumerated optimum. gap 0.5: whatever the
-- solver stops with is a load that fits, its bound is at least the optimum,
-- and an 'exact' label implies the optimum (not the converse: an optimal
-- incumbent without a proof is correctly 'feasible'). The solve is single-
-- threaded with a fixed seed, so the loose run is pinned as 'feasible': if a
-- HiGHS upgrade changes that, this check fails and the example is updated.
SELECT p.r.guarantee = 'exact' AND p.r.total_value = optimum AND p.r.gap = 0 AS default_gap_proves_enumerated_optimum,
       l.r.guarantee = 'feasible' AS loose_run_is_feasible,
       l.r.bound >= optimum - 1e-9 AND l.r.total_value <= optimum AS loose_bound_brackets_optimum,
       l.r.guarantee <> 'exact' OR l.r.total_value = optimum AS exact_only_when_optimal,
       list_sum([l.w[i][1] FOR i IN range(1, 15) IF l.r.selected[i]]) <= 1000.0
           AND list_sum([l.w[i][2] FOR i IN range(1, 15) IF l.r.selected[i]]) <= 20.0 AS loose_load_fits_both_dimensions
FROM truck_proven p, truck_loose l, truck_optimum;

-- ============================================================================
-- SECTION 6: 'refused' - above a documented limit
-- ============================================================================
-- pack_vector_exact takes at most 40 items, knapsack_md_exact at most 100.
-- Above that they refuse, every other field NULL; best_of still answers.

.print ''
.print '>>> SECTION 6: Refused above the limits'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE big AS
SELECT list([(i * 37) % 10 + 1, (i * 53) % 7 + 1]::DOUBLE[] ORDER BY i) AS sizes,
       list(((i * 31) % 17 + 1)::DOUBLE ORDER BY i) AS vals
FROM range(200) t(i);

CREATE OR REPLACE TABLE big_results AS
SELECT opt_pack_vector_exact(sizes, [20.0, 20.0]) AS pv_exact, opt_pack_vector_best_of(sizes, [20.0, 20.0]) AS pv_best,
       opt_knapsack_md_exact(vals, sizes, [200.0, 150.0]) AS kn_exact, opt_knapsack_md_best_of(vals, sizes, [200.0, 150.0]) AS kn_best
FROM big;

SELECT pv_exact.guarantee AS pack_vector_exact, pv_best.guarantee AS pack_vector_best_of,
       kn_exact.guarantee AS knapsack_md_exact, kn_best.guarantee AS knapsack_md_best_of FROM big_results;

SELECT pv_exact.guarantee = 'refused' AND pv_exact.bins_used IS NULL AND pv_exact.assignment IS NULL
           AND pv_exact.loads IS NULL AND pv_exact.bound IS NULL AND pv_exact.gap IS NULL AS vector_exact_refused_all_null,
       kn_exact.guarantee = 'refused' AND kn_exact.selected IS NULL AND kn_exact.total_value IS NULL
           AND kn_exact.total_weight IS NULL AND kn_exact.bound IS NULL AND kn_exact.gap IS NULL AS md_exact_refused_all_null,
       pv_best.guarantee <> 'refused' AND pv_best.bins_used >= pv_best.bound AS vector_best_of_still_answers,
       kn_best.guarantee <> 'refused' AND kn_best.total_value <= kn_best.bound AS md_best_of_still_answers
FROM big_results;

-- best_of's vector packing fits in every dimension (item-order list_sum).
SELECT max(load) <= 20.0 AS vector_best_of_fits_every_dimension
FROM (SELECT pv_best.assignment[i] AS bin, d, list_sum(list(sizes[i][d] ORDER BY i)) AS load
      FROM big_results, big, range(1, 201) a(i), range(1, 3) b(d) GROUP BY ALL);

-- ============================================================================
-- SECTION 7: Proven infeasible - status 'infeasible', the violated constraint
-- ============================================================================
-- No plan exists: the result is 'exact' (the infeasibility is proven), with
-- no plan, and names the constraint group to relax.

.print ''
.print '>>> SECTION 7: Infeasible - a budget and an oven that cannot be met'
.print '-----------------------------------------------------------------------------'

-- MCKP: three regions must each get a spend level; the cheapest costs 5
-- each, and the budget is 12.
CREATE OR REPLACE TABLE campaign AS SELECT * FROM (VALUES
    (1, 'low', 1.0, 5.0), (1, 'high', 2.0, 9.0), (2, 'low', 1.0, 5.0), (2, 'high', 2.0, 9.0),
    (3, 'low', 1.0, 5.0), (3, 'high', 2.0, 9.0)) t(region, level, lift, spend);

SELECT (SELECT sum(c) FROM (SELECT min(spend) AS c FROM campaign GROUP BY region)) > 12.0 AS cheapest_plan_over_budget;

CREATE OR REPLACE TABLE campaign_plan AS
FROM opt_mckp_by('campaign', 'region', 'level', 'lift', 'spend', budget := 12.0,
                 algorithms := ['greedy_incremental', 'lp_rounding', 'exact', 'best_of']);

SELECT model_id, any_value(status) AS status, any_value(violated) AS violated, any_value(guarantee) AS guarantee,
       count(*) AS option_rows, count(selected) AS selected_rows
FROM campaign_plan GROUP BY model_id ORDER BY model_id;

SELECT bool_and(status = 'infeasible') AS every_mckp_member_says_infeasible,
       bool_and(violated = 'budget[1]') AS names_the_budget,
       bool_and(selected IS NULL) AS no_plan_returned,
       bool_and(guarantee = 'exact') AS infeasibility_is_proven
FROM campaign_plan;

-- A proven-infeasible result is 'exact' about the infeasibility, but there is no
-- plan to be optimal: the summaries report proven_optimal 0 for it.
SELECT bool_and(value = 0.0) AS infeasible_mckp_is_not_proven_optimal
FROM opt_mckp_objectives_by('campaign', 'region', 'level', 'lift', 'spend', budget := 12.0,
                            algorithms := ['greedy_incremental', 'lp_rounding', 'exact', 'best_of'])
WHERE metric = 'proven_optimal';

SELECT r.status = 'infeasible' AND r.violated = 'budget[1]' AND r.chosen IS NULL AND r.total_value IS NULL AS scalar_infeasible_no_plan
FROM (SELECT opt_mckp_exact([1, 1, 2, 2, 3, 3], [1.0, 2.0, 1.0, 2.0, 1.0, 2.0],
                            [[5.0], [9.0], [5.0], [9.0], [5.0], [9.0]], [12.0]) AS r);

-- Lot sizing: a bakery with an oven of 140 minutes a day, 60 on day 3, and a
-- holiday order of 200 extra cakes for day 3. One minute per unit: days 1-3
-- offer 340 minutes against 400 units due by day 3. Backlog is forbidden.
CREATE OR REPLACE TABLE bk_demand AS
SELECT item, period, qty + CASE WHEN item = 'cake' AND period = 3 THEN 200.0 ELSE 0.0 END AS qty
FROM (VALUES
 ('bread', 1, 30.0), ('bread', 2, 20.0), ('bread', 3, 40.0), ('bread', 4, 20.0), ('bread', 5, 30.0), ('bread', 6, 20.0),
 ('cake',  1, 10.0), ('cake',  2, 10.0), ('cake',  3, 20.0), ('cake',  4, 10.0), ('cake',  5, 10.0), ('cake',  6, 10.0),
 ('rolls', 1, 20.0), ('rolls', 2, 20.0), ('rolls', 3, 30.0), ('rolls', 4, 10.0), ('rolls', 5, 20.0), ('rolls', 6, 20.0))
 t(item, period, qty);
CREATE OR REPLACE TABLE bk_items AS SELECT * FROM (VALUES
 ('bread', 0.5, 60.0, 20.0, 10.0), ('cake', 1.0, 80.0, 25.0, 10.0), ('rolls', 0.4, 50.0, 15.0, 10.0))
 t(item, holding_cost, setup_cost, setup_time, lot_multiple);
CREATE OR REPLACE TABLE bk_usage AS SELECT item, 'oven' AS resource, 1.0 AS time_per_unit FROM bk_items;
CREATE OR REPLACE TABLE bk_capacity AS
SELECT 'oven' AS resource, p AS period, CASE WHEN p = 3 THEN 60.0 ELSE 140.0 END AS available FROM range(1, 7) r(p);

-- Independent proof: oven minutes through day 3 < minutes the units due by day 3 need.
SELECT (SELECT sum(available) FROM bk_capacity WHERE period <= 3)
     < (SELECT sum(qty * time_per_unit) FROM bk_demand JOIN bk_usage USING (item) WHERE period <= 3) AS oven_cannot_bake_in_time;

CREATE OR REPLACE TABLE bk_plan AS
FROM opt_lotsize_by('bk_demand', 'bk_items', 'bk_usage', 'bk_capacity',
                    algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

SELECT model_id, any_value(status) AS status, any_value(violated) AS violated, any_value(guarantee) AS guarantee,
       count(production) AS planned_rows
FROM bk_plan GROUP BY model_id ORDER BY model_id;

SELECT bool_and(status = 'infeasible') AS every_lotsize_member_says_infeasible,
       bool_and(violated = 'capacity[oven,p3]') AS names_the_oven_on_day_3,
       bool_and(production IS NULL) AS no_production_plan,
       bool_and(guarantee = 'exact') AS infeasibility_is_proven
FROM bk_plan;

SELECT bool_and(value = 0.0) AS infeasible_lotsize_is_not_proven_optimal
FROM opt_lotsize_objectives_by('bk_demand', 'bk_items', 'bk_usage', 'bk_capacity',
                               algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of'])
WHERE metric = 'proven_optimal';

.print ''
.print 'Done.'
