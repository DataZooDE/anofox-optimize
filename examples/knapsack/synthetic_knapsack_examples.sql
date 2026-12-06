-- ============================================================================
-- Knapsack Examples - Synthetic Data
-- ============================================================================
-- Business case: which shipments go on today's vehicle.
--   * opt_knapsack_*    : two depot vans with a payload of 20 (one dimension).
--   * opt_knapsack_md_* : a truck limited by BOTH 1000 kg and 20 m3, loading
--                         heavy-but-small and light-but-bulky consignments.
--
-- Every optimum below is proven in SQL by enumerating every subset (2^16 for
-- the north van, 2^5 for the south van, 2^14 for the truck), never by trusting
-- the extension's 'exact' label. A selection fits when its weights, summed in
-- item order with list_sum in doubles, are within capacity, no tolerance.
--
-- Every query whose result row is made only of booleans is a CHECK: the
-- example fails if any of its columns is false.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/knapsack/synthetic_knapsack_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'KNAPSACK EXAMPLES - opt_knapsack_* and opt_knapsack_md_*'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The shipments and the enumerated optimum
-- ============================================================================

.print ''
.print '>>> SECTION 1: Two depot vans (payload 20), optimum by enumeration'
.print '-----------------------------------------------------------------------------'

-- North: 16 shipments, value loosely proportional to weight (the case where
-- picking by value alone goes wrong). South: 5 crates where the best-ratio
-- crate blocks the optimal pair. Deterministic formulas, no random().
CREATE OR REPLACE TABLE van_shipments AS
SELECT 'north' AS depot, k AS shipment, (3 + (k * 7) % 11)::DOUBLE AS weight,
       ((3 + (k * 7) % 11) * 2 + (k * 5) % 7)::DOUBLE AS value
FROM range(0, 16) t(k)
UNION ALL
SELECT 'south', k, kg, val FROM (VALUES (0, 2.0, 11.0), (1, 19.0, 27.0), (2, 10.0, 18.0), (3, 10.0, 18.0), (4, 7.0, 2.0))
    t(k, kg, val);

.print 'Shipments per depot:'
SELECT depot, count(*) AS shipments, sum(weight) AS total_weight, sum(value) AS total_value
FROM van_shipments GROUP BY depot ORDER BY depot;

-- The optimum per depot: every subset (bit mask) of shipments, weights summed
-- in shipment order, the best value among those within the payload.
CREATE OR REPLACE TABLE van_optimum AS
WITH subsets AS (
    SELECT depot, mask, list_sum(list(value ORDER BY shipment)) AS v, list_sum(list(weight ORDER BY shipment)) AS w
    FROM van_shipments, range(1, 65536) m(mask)
    WHERE (mask >> shipment) & 1 = 1 AND mask < (1 << (SELECT count(*) FROM van_shipments s WHERE s.depot = van_shipments.depot))
    GROUP BY depot, mask)
SELECT depot, max(v) AS optimum FROM subsets WHERE w <= 20.0 GROUP BY depot;

.print 'Enumerated optimum:'
SELECT * FROM van_optimum ORDER BY depot;

-- The Dantzig bound (LP relaxation), recomputed in SQL: shipments that can
-- fit, by value per weight, the critical one taken fractionally.
CREATE OR REPLACE TABLE van_dantzig AS
WITH o AS (SELECT depot, value, weight,
                  sum(weight) OVER (PARTITION BY depot ORDER BY value / weight DESC, shipment ROWS UNBOUNDED PRECEDING) AS cum
           FROM van_shipments WHERE weight <= 20.0 AND value > 0)
SELECT depot, sum(CASE WHEN cum <= 20.0 THEN value
                       WHEN cum - weight < 20.0 THEN value * (20.0 - (cum - weight)) / weight
                       ELSE 0 END) AS dantzig
FROM o GROUP BY depot;

SELECT bool_and(dantzig >= optimum) AS dantzig_bound_above_enumerated_optimum
FROM van_dantzig JOIN van_optimum USING (depot);

-- ============================================================================
-- SECTION 2: Every scalar member, per depot
-- ============================================================================
-- Same signature for every member: (values DOUBLE[], weights DOUBLE[], capacity DOUBLE).

.print ''
.print '>>> SECTION 2: Scalar members per depot'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE van_results AS
WITH l AS (SELECT depot, list(value ORDER BY shipment) AS v, list(weight ORDER BY shipment) AS w
           FROM van_shipments GROUP BY depot)
SELECT depot, w, unnest(['greedy_value', 'greedy_ratio', 'best_of']) AS member,
       unnest([opt_knapsack_greedy_value(v, w, 20.0), opt_knapsack_greedy_ratio(v, w, 20.0),
               opt_knapsack_best_of(v, w, 20.0)]) AS r
FROM l;

SELECT depot, member, r.total_value, r.total_weight, r.guarantee, round(r.bound, 2) AS bound, round(r.gap, 4) AS gap
FROM van_results ORDER BY depot, r.total_value, member;

-- knapsack_exact is an alias of best_of (it always returned the same value),
-- and anofox_optimize_* is the canonical name of every opt_* alias.
SELECT opt_knapsack_exact(v, w, 20.0) = opt_knapsack_best_of(v, w, 20.0) AS knapsack_exact_is_best_of,
       opt_knapsack_greedy_ratio(v, w, 20.0) = anofox_optimize_knapsack_greedy_ratio(v, w, 20.0) AS alias_matches_canonical
FROM (SELECT list(value ORDER BY shipment) AS v, list(weight ORDER BY shipment) AS w FROM van_shipments WHERE depot = 'north');

-- best_of reaches the enumerated optimum; greedy_value (the weak member) is
-- measurably below it on both depots, and so is greedy_ratio.
SELECT bool_and(r.total_value = optimum) FILTER (WHERE member = 'best_of') AS best_of_matches_enumerated_optimum,
       bool_and(r.total_value <= 0.8 * optimum) FILTER (WHERE member = 'greedy_value') AS greedy_value_at_least_20pct_below,
       bool_and(r.total_value < optimum) FILTER (WHERE member = 'greedy_ratio') AS greedy_ratio_below_optimum,
       bool_and(r.total_value <= optimum) AS nobody_beats_the_optimum
FROM van_results JOIN van_optimum USING (depot);

-- Feasibility of every member, by the fit rule: one boolean per shipment,
-- the selected weights summed in shipment order within the payload, and
-- total_weight is exactly that sum.
SELECT bool_and(len(r.selected) = len(w)) AS one_flag_per_shipment,
       bool_and(coalesce(list_sum([w[i] FOR i IN range(1, len(w) + 1) IF r.selected[i]]), 0) <= 20.0) AS every_load_within_payload,
       bool_and(coalesce(list_sum([w[i] FOR i IN range(1, len(w) + 1) IF r.selected[i]]), 0) = r.total_weight)
           AS total_weight_is_item_order_sum
FROM van_results;

-- ============================================================================
-- SECTION 3: The long form on a table (opt_knapsack_by)
-- ============================================================================

.print ''
.print '>>> SECTION 3: opt_knapsack_by - one row per shipment, both depots'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE van_plan AS
FROM opt_knapsack_by('van_shipments', 'shipment', 'value', 'weight', 20.0, group_col := 'depot',
                     algorithms := ['greedy_value', 'greedy_ratio', 'best_of']);

.print 'The best_of load of the north van:'
SELECT item AS shipment, weight, value FROM van_plan
WHERE depot = 'north' AND model_id = 'best_of' AND selected ORDER BY item;

SELECT (SELECT count(*) = 0 FROM (SELECT depot, model_id, item FROM van_plan GROUP BY ALL HAVING count(*) <> 1))
           AS one_row_per_shipment_and_member,
       (SELECT count(*) = 0 FROM (SELECT depot, model_id, any_value(capacity) AS cap,
                                         coalesce(list_sum(list(weight ORDER BY item) FILTER (WHERE selected)), 0) AS load
                                  FROM van_plan GROUP BY ALL) WHERE load > cap) AS no_van_over_payload,
       (SELECT bool_and(v = optimum) FROM (SELECT depot, sum(value) FILTER (WHERE selected) AS v FROM van_plan
                                          WHERE model_id = 'best_of' GROUP BY depot) JOIN van_optimum USING (depot))
           AS long_form_best_of_is_optimal;

-- ============================================================================
-- SECTION 4: Comparing members with opt_knapsack_objectives_by
-- ============================================================================

.print ''
.print '>>> SECTION 4: opt_knapsack_objectives_by - the spread'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE van_scores AS
PIVOT (FROM opt_knapsack_objectives_by('van_shipments', 'shipment', 'value', 'weight', 20.0, group_col := 'depot',
           algorithms := ['greedy_value', 'greedy_ratio', 'best_of']))
ON metric USING any_value(value) GROUP BY depot, model_id;

SELECT depot, model_id, total_value, total_weight, items_selected, round(bound, 2) AS bound, round(gap, 4) AS gap, proven_optimal
FROM van_scores ORDER BY depot, total_value, model_id;

-- ============================================================================
-- SECTION 5: Reading the certificate
-- ============================================================================
-- bound is an UPPER bound on total_value. 'exact' means the DP proved it
-- (bound = total_value, gap 0); the greedy members report 'heuristic' with
-- the Dantzig bound and gap = (bound - total_value) / max(|total_value|, 1).

.print ''
.print '>>> SECTION 5: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT bool_and(proven_optimal = 1.0 AND gap = 0 AND bound = total_value AND total_value = optimum)
           FILTER (WHERE model_id = 'best_of') AS best_of_exact_gap_zero_value_equals_bound,
       bool_and(proven_optimal = 0.0 AND abs(bound - dantzig) <= 1e-9 * dantzig)
           FILTER (WHERE model_id <> 'best_of') AS greedy_bound_is_sql_dantzig_bound,
       bool_and(bound >= optimum) AS every_bound_is_above_the_optimum,
       bool_and(abs(gap - (bound - total_value) / greatest(abs(total_value), 1)) < 1e-12) AS gap_formula_holds
FROM van_scores JOIN van_optimum USING (depot) JOIN van_dantzig USING (depot);

-- ============================================================================
-- SECTION 5b: Decimal payloads - tonnes weighed to the gram
-- ============================================================================
-- A courier van with a 3.5 t payload; parcels weighed in tonnes to the gram (six
-- decimals). best_of scales weights and capacity by the smallest power of ten up
-- to 10^6 that makes them whole (here 10^6: a 12 x 3.5 million cell table), runs
-- its DP, and re-checks the answer by the item-order sum in doubles against
-- 3.5 t. Only an answer that passes is 'exact'. Thirds, nine decimals, or a table
-- past the limits are rounded to 0.0001 and stay 'heuristic'.

.print ''
.print '>>> SECTION 5b: Tonnes to the gram'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE parcel_van AS SELECT
  [58.0, 45.0, 84.0, 26.0, 91.0, 78.0, 29.0, 79.0, 30.0, 59.0, 34.0, 29.0]::DOUBLE[] AS v,
  [0.588599, 0.381019, 0.981121, 0.286924, 0.843058, 0.638827, 0.269599, 0.808923, 0.244995,
   0.720375, 0.283827, 0.308856]::DOUBLE[] AS t,
  3.5::DOUBLE AS payload_t;

-- The optimum by enumerating all 2^12 = 4096 loads, summed in parcel order.
CREATE OR REPLACE TABLE parcel_optimum AS
SELECT max(coalesce(list_sum(list_filter(v, lambda x, i: (mask >> (i - 1)) & 1 = 1)), 0))
           FILTER (coalesce(list_sum(list_filter(t, lambda x, i: (mask >> (i - 1)) & 1 = 1)), 0) <= payload_t) AS optimum
FROM parcel_van, range(0, 4096) m(mask);

CREATE OR REPLACE TABLE parcel_results AS
SELECT t, payload_t, opt_knapsack_best_of(v, t, payload_t) AS b, opt_knapsack_greedy_ratio(v, t, payload_t) AS g,
       opt_knapsack_best_of([1.0, 1.0, 1.0, 1.6], [1/3, 1/3, 1/3, 0.5], 1.0) AS thirds,
       opt_knapsack_best_of([1.0, 1.0, 1.0], [0.1, 0.2, 0.3], 0.6) AS tenths
FROM parcel_van;

SELECT optimum, b.total_value AS best_of, b.guarantee, g.total_value AS greedy_ratio, g.guarantee AS greedy_guarantee
FROM parcel_results, parcel_optimum;

SELECT b.total_value = optimum AND b.guarantee = 'exact' AND b.gap = 0 AS gram_precision_best_of_is_proven_optimal,
       coalesce(list_sum(list_filter(t, lambda x, i: b.selected[i])), 0) <= payload_t AS best_of_load_fits_by_ordered_sum,
       g.total_value < optimum AND g.guarantee = 'heuristic' AS greedy_ratio_falls_short,
       thirds.guarantee = 'heuristic' AS thirds_are_rounded_and_not_proven,
       -- 0.1 + 0.2 + 0.3 is 6 units of 0.1 but 0.6000000000000001 > 0.6 in doubles:
       -- the scaled DP's set never comes back; a pair worth 2 does, unproven.
       list_sum([0.1, 0.2, 0.3]::DOUBLE[]) > 0.6 AND tenths.total_value = 2
           AND coalesce(list_sum(list_filter([0.1, 0.2, 0.3]::DOUBLE[], lambda x, i: tenths.selected[i])), 0) <= 0.6
           AND tenths.guarantee = 'heuristic' AS tenths_never_return_the_set_that_does_not_fit
FROM parcel_results, parcel_optimum;

-- ============================================================================
-- SECTION 6: Multi-dimensional knapsack - a truck, 1000 kg and 20 m3
-- ============================================================================

.print ''
.print '>>> SECTION 6: opt_knapsack_md_* - truck loading over kg and m3'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE consignments AS SELECT * FROM (VALUES
(1, 264, 270, 1), (2, 375, 340, 3), (3, 513, 260, 9), (4, 738, 90, 12), (5, 570, 360, 9),
(6, 407, 330, 5), (7, 564, 100, 9), (8, 488, 50, 11), (9, 240, 250, 2), (10, 532, 410, 3),
(11, 479, 300, 8), (12, 439, 360, 9), (13, 578, 50, 10), (14, 469, 60, 10)
) t(item, value, kg, m3);

CREATE OR REPLACE TABLE truck AS SELECT * FROM (VALUES ('kg', 1000.0), ('m3', 20.0)) t(dim, capacity);

-- The optimum, by enumerating all 2^14 = 16384 loads in SQL.
CREATE OR REPLACE TABLE truck_optimum AS
SELECT max(v) AS optimum FROM (
  SELECT mask, list_sum(list(value::DOUBLE ORDER BY item)) AS v, list_sum(list(kg::DOUBLE ORDER BY item)) AS w1,
         list_sum(list(m3::DOUBLE ORDER BY item)) AS w2
  FROM range(1, 16384) m(mask), consignments WHERE (mask >> (item - 1)) & 1 = 1 GROUP BY mask)
WHERE w1 <= 1000 AND w2 <= 20;

.print 'Enumerated optimum (truck):'
FROM truck_optimum;

CREATE OR REPLACE TABLE truck_lists AS
SELECT list(value::DOUBLE ORDER BY item) AS v, list([kg, m3]::DOUBLE[] ORDER BY item) AS w, [1000.0, 20.0] AS cap
FROM consignments;

CREATE OR REPLACE TABLE truck_results AS
SELECT unnest(['greedy_dominant', 'greedy_surrogate', 'exact', 'best_of']) AS member,
       unnest([opt_knapsack_md_greedy_dominant(v, w, cap), opt_knapsack_md_greedy_surrogate(v, w, cap),
               opt_knapsack_md_exact(v, w, cap), opt_knapsack_md_best_of(v, w, cap)]) AS r, w
FROM truck_lists;

.print 'Scalar members (values DOUBLE[], weights DOUBLE[][], capacity DOUBLE[]):'
SELECT member, r.total_value, r.total_weight, r.guarantee, round(r.bound, 2) AS bound, round(r.gap, 4) AS gap
FROM truck_results ORDER BY r.total_value, member;

SELECT bool_and(r.total_value = optimum AND r.guarantee = 'exact') FILTER (WHERE member IN ('exact', 'best_of'))
           AS exact_and_best_of_match_enumerated_optimum,
       bool_and(r.total_value <= 0.9 * optimum) FILTER (WHERE member = 'greedy_dominant')
           AS greedy_dominant_at_least_10pct_below,
       bool_and(r.total_value < optimum) FILTER (WHERE member = 'greedy_surrogate') AS greedy_surrogate_below_optimum,
       bool_and(r.bound >= optimum - 1e-9) AS every_lp_bound_above_optimum,
       bool_and(r.guarantee = 'heuristic' AND r.gap > 0) FILTER (WHERE member LIKE 'greedy%') AS greedy_members_say_heuristic
FROM truck_results, truck_optimum;

-- The LP bound, bracketed in SQL: it is at least the enumerated optimum and at
-- most the smaller of the two single-dimension Dantzig bounds (the LP with both
-- constraints can only be tighter than either one alone).
CREATE OR REPLACE TABLE truck_dantzig AS
WITH d AS (SELECT 'kg' AS dim, item, value::DOUBLE AS value, kg::DOUBLE AS w, 1000.0 AS cap FROM consignments
           UNION ALL SELECT 'm3', item, value, m3, 20.0 FROM consignments),
     o AS (SELECT dim, value, w, cap, sum(w) OVER (PARTITION BY dim ORDER BY value / w DESC, item ROWS UNBOUNDED PRECEDING) AS cum
           FROM d WHERE w <= cap)
SELECT min(bound) AS tighter_single_dim_bound FROM (
    SELECT dim, sum(CASE WHEN cum <= cap THEN value WHEN cum - w < cap THEN value * (cap - (cum - w)) / w ELSE 0 END) AS bound
    FROM o GROUP BY dim);

SELECT bool_and(r.bound <= tighter_single_dim_bound + 1e-9) FILTER (WHERE member LIKE 'greedy%')
           AS lp_bound_at_most_single_dim_dantzig,
       bool_and(r.bound >= optimum - 1e-9) FILTER (WHERE member LIKE 'greedy%') AS lp_bound_at_least_optimum
FROM truck_results, truck_dantzig, truck_optimum;

-- Feasibility in EVERY dimension, by the fit rule, from the scalar results.
SELECT bool_and(coalesce(list_sum([w[i][1] FOR i IN range(1, 15) IF r.selected[i]]), 0) <= 1000.0) AS within_1000_kg,
       bool_and(coalesce(list_sum([w[i][2] FOR i IN range(1, 15) IF r.selected[i]]), 0) <= 20.0) AS within_20_m3
FROM truck_results;

-- The long form: one row per consignment and dimension.
CREATE OR REPLACE TABLE truck_plan AS
FROM opt_knapsack_md_by('(SELECT item, ''kg'' AS dim, value, kg AS amount FROM consignments
                          UNION ALL SELECT item, ''m3'', value, m3 FROM consignments)',
                        'item', 'dim', 'value', 'amount', 'truck',
                        algorithms := ['greedy_dominant', 'greedy_surrogate', 'exact', 'best_of']);

SELECT (SELECT count(*) = 0 FROM (SELECT model_id, dim, any_value(capacity) AS cap,
                                         coalesce(list_sum(list(weight ORDER BY item) FILTER (WHERE selected)), 0) AS load
                                  FROM truck_plan GROUP BY ALL) WHERE load > cap) AS no_dimension_over_capacity,
       (SELECT count(*) = 0 FROM (SELECT model_id, item FROM truck_plan GROUP BY ALL
                                  HAVING count(DISTINCT selected) <> 1 OR count(*) <> 2)) AS selection_consistent_across_dims;

CREATE OR REPLACE TABLE truck_scores AS
PIVOT (FROM opt_knapsack_md_objectives_by('(SELECT item, ''kg'' AS dim, value, kg AS amount FROM consignments
                                             UNION ALL SELECT item, ''m3'', value, m3 FROM consignments)',
                                          'item', 'dim', 'value', 'amount', 'truck',
                                          algorithms := ['greedy_dominant', 'greedy_surrogate', 'exact', 'best_of']))
ON metric USING any_value(value) GROUP BY model_id;

SELECT model_id, total_value, items_selected, round(bound, 2) AS bound, round(gap, 4) AS gap, proven_optimal
FROM truck_scores ORDER BY total_value, model_id;

SELECT bool_and((proven_optimal = 1.0) = (total_value = optimum)) AS proven_optimal_exactly_when_optimal,
       bool_and(gap = 0) FILTER (WHERE proven_optimal = 1.0) AS exact_has_gap_zero,
       bool_and(bound >= total_value) AS bound_is_an_upper_bound
FROM truck_scores, truck_optimum;

.print ''
.print 'Done.'
