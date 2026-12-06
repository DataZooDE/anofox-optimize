-- ============================================================================
-- Waves Examples - Synthetic Data
-- ============================================================================
-- Business case: a warehouse releases customer orders to the pickers in WAVES.
-- Each wave is one pick cart of 1.0 m3; an order cannot be split. Urgent orders
-- (high priority) should ship in early waves, so the objective is the
-- priority-weighted mean wave, sum(wave * priority) / sum(priority), lower is
-- better. Two zones: ambient (10 orders) and chilled (9 orders whose volumes are
-- multiples of 0.1 m3, where floating point decides what fits).
--
-- The optimum of each zone is proven in plain SQL by a dynamic program over the
-- set of released orders and the wave count, without calling the extension.
--
-- Every query whose result row is made only of booleans is a CHECK: the
-- example fails if any of its columns is false.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/waves/synthetic_waves_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'WAVES EXAMPLES - opt_wave_*'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The orders
-- ============================================================================

.print ''
.print '>>> SECTION 1: Two zones of orders, one 1.0 m3 cart per wave'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE pick_orders AS
SELECT * FROM (VALUES
 ('ambient', 1001, 0.85, 1.0), ('ambient', 1002, 0.15, 8.0), ('ambient', 1003, 0.45, 2.0), ('ambient', 1004, 0.225, 9.0),
 ('ambient', 1005, 0.675, 3.0), ('ambient', 1006, 0.3, 1.0), ('ambient', 1007, 0.125, 10.0), ('ambient', 1008, 0.55, 5.0),
 ('ambient', 1009, 0.4, 2.0), ('ambient', 1010, 0.2, 6.0),
 ('chilled', 2001, 0.4, 7.0), ('chilled', 2002, 0.2, 2.0), ('chilled', 2003, 0.3, 3.0), ('chilled', 2004, 0.1, 1.0),
 ('chilled', 2005, 0.6, 2.0), ('chilled', 2006, 0.3, 6.0), ('chilled', 2007, 0.5, 1.0), ('chilled', 2008, 0.2, 9.0),
 ('chilled', 2009, 0.7, 4.0)) t(zone, order_id, volume, priority);

-- The scalar inputs per zone, orders in order_id order (the "input order" the
-- capacity check sums in).
CREATE OR REPLACE TABLE zone_inputs AS
SELECT zone, list(order_id ORDER BY order_id) AS order_ids, list(volume::DOUBLE ORDER BY order_id) AS sizes,
       list(priority::DOUBLE ORDER BY order_id) AS prios, count(*)::BIGINT AS n, 1.0::DOUBLE AS cap
FROM pick_orders GROUP BY zone;

SELECT zone, n AS orders, list_sum(sizes) AS total_m3, ceil(list_sum(sizes) / cap) AS fewest_carts_possible,
       list_sum(prios) AS total_priority
FROM zone_inputs ORDER BY zone;

-- ============================================================================
-- SECTION 2: The optimum, proven by dynamic programming
-- ============================================================================
-- A cart load fits when its volumes, summed in order_id order with list_sum in
-- doubles, are at most 1.0. The DP releases one fitting cart per step; the k-th
-- cart costs k * (its priority). Per (released set, carts so far) only the
-- cheapest way is kept, which is exact because later carts cost the same either way.

.print ''
.print '>>> SECTION 2: DP over (released orders, carts used)'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE fitting_carts AS
WITH idx AS (SELECT zone, order_id, row_number() OVER (PARTITION BY zone ORDER BY order_id) - 1 AS i,
                    volume::DOUBLE AS v, priority::DOUBLE AS pr FROM pick_orders)
SELECT idx.zone, m AS mask, sum(pr) AS cart_priority, list_sum(list(v ORDER BY i)) AS load
FROM zone_inputs z, range(1, 1024) r(m), idx
WHERE idx.zone = z.zone AND m < (1 << z.n) AND (m >> i) & 1 = 1
GROUP BY idx.zone, m HAVING list_sum(list(v ORDER BY i)) <= 1.0;

CREATE OR REPLACE TABLE dp_optimum AS
WITH RECURSIVE st(zone, mask, carts, cost) AS (
    SELECT zone, 0::BIGINT, 0::BIGINT, 0.0::DOUBLE FROM zone_inputs
    UNION ALL
    SELECT * FROM (
        SELECT st.zone, st.mask | f.mask AS mask, st.carts + 1 AS carts, st.cost + (st.carts + 1) * f.cart_priority AS cost
        FROM st JOIN fitting_carts f ON f.zone = st.zone AND st.mask & f.mask = 0)
    QUALIFY row_number() OVER (PARTITION BY zone, mask ORDER BY cost) = 1)
SELECT st.zone, min(cost) / any_value(list_sum(prios)) AS optimum, arg_min(carts, cost) AS carts_at_optimum
FROM st JOIN zone_inputs z USING (zone) WHERE mask = (1 << z.n) - 1 GROUP BY st.zone;

SELECT zone, round(optimum, 4) AS optimum, carts_at_optimum FROM dp_optimum ORDER BY zone;

SELECT bool_and(abs(optimum - CASE zone WHEN 'ambient' THEN 70.0 / 47 ELSE 53.0 / 35 END) < 1e-12)
           AS optimum_is_70_47_ambient_and_53_35_chilled
FROM dp_optimum;

-- ============================================================================
-- SECTION 3: Every member (scalar calls)
-- ============================================================================

.print ''
.print '>>> SECTION 3: as_given, priority_first, priority_density, fewest_waves, best_of'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE runs AS
SELECT zone, order_ids, sizes, prios, n, cap, algo, r
FROM zone_inputs, LATERAL (
    SELECT * FROM (VALUES
        ('as_given',         opt_wave_as_given(sizes, prios, cap)),
        ('priority_first',   opt_wave_priority_first(sizes, prios, cap)),
        ('priority_density', opt_wave_priority_density(sizes, prios, cap)),
        ('fewest_waves',     opt_wave_fewest_waves(sizes, prios, cap)),
        ('best_of',          opt_wave_best_of(sizes, prios, cap))) v(algo, r));

SELECT zone, algo, round(r.avg_weighted_wave, 4) AS avg_weighted_wave, list_max(r.wave) AS carts, r.wave,
       r.guarantee, round(r.bound, 4) AS bound, round(r.gap, 3) AS gap
FROM runs ORDER BY zone, r.avg_weighted_wave DESC, algo;

-- Feasibility: one wave per order, waves numbered 1..k with none empty, and every cart's
-- volumes, summed in order_id order with list_sum in doubles, within 1.0 - no tolerance.
SELECT bool_and(len(r.wave) = n AND list_min(r.wave) = 1
                AND len(list_distinct(r.wave)) = list_max(r.wave)) AS one_wave_per_order_numbered_1_to_k,
       bool_and(abs(r.avg_weighted_wave - list_sum(list_transform(r.wave, lambda w, i: w * prios[i])) / list_sum(prios)) < 1e-12)
           AS reported_objective_matches_the_waves,
       bool_and(list_max(r.wave) >= ceil(list_sum(sizes) / cap)) AS never_fewer_carts_than_total_volume_allows
FROM runs;

SELECT count(*) > 0 AS loads_checked, bool_and(load <= cap) AS every_cart_within_capacity
FROM (SELECT zone, algo, r.wave[i] AS w, any_value(cap) AS cap, list_sum(list(sizes[i] ORDER BY i)) AS load
      FROM runs, generate_series(1, n) g(i) GROUP BY zone, algo, r.wave[i]);

-- Spread. fewest_waves minimizes the NUMBER of carts and meets the volume bound
-- (4 carts), but that is the wrong objective: it ships urgent orders late and is the
-- worst member in both zones. as_given (order_id order) is the other weak baseline.
SELECT bool_and(r.avg_weighted_wave > o.optimum + 0.5) FILTER (WHERE algo IN ('as_given', 'fewest_waves'))
           AS as_given_and_fewest_waves_are_far_from_optimal,
       bool_and(list_max(r.wave) = ceil(list_sum(sizes) / cap)) FILTER (WHERE algo = 'fewest_waves')
           AS fewest_waves_uses_the_fewest_carts_possible,
       bool_and(r.avg_weighted_wave >= o.optimum - 1e-12) AS no_member_beats_the_optimum,
       bool_and(abs(r.avg_weighted_wave - o.optimum) < 1e-12) FILTER (WHERE zone = 'ambient' AND algo = 'best_of')
           AS best_of_is_optimal_in_ambient,
       bool_and(r.avg_weighted_wave > o.optimum + 0.05) FILTER (WHERE zone = 'chilled' AND algo = 'best_of')
           AS best_of_misses_the_optimum_in_chilled
FROM runs JOIN dp_optimum o USING (zone);

-- In ambient the optimum needs 5 carts where 4 would do: one more cart lets the
-- urgent small orders go first.
SELECT bool_and(carts_at_optimum = 5) FILTER (WHERE zone = 'ambient') AS ambient_optimum_uses_an_extra_cart
FROM dp_optimum;

-- ============================================================================
-- SECTION 4: Reading the certificate
-- ============================================================================
-- bound is a LOWER bound on avg_weighted_wave from the fractional relaxation (orders
-- split across carts, highest priority per m3 first); gap = (value - bound) / max(value, 1).
-- guarantee is 'exact' only when the waves meet the bound - not the case here.

.print ''
.print '>>> SECTION 4: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT zone, round(any_value(r.bound), 4) AS bound, round(any_value(optimum), 4) AS proven_optimum
FROM runs JOIN dp_optimum USING (zone) GROUP BY zone ORDER BY zone;

SELECT bool_and(r.bound <= optimum) AS bound_is_a_valid_lower_bound,
       bool_and(r.guarantee = 'heuristic') AS no_member_claims_a_proof_here,
       bool_and(abs(r.gap - (r.avg_weighted_wave - r.bound) / greatest(r.avg_weighted_wave, 1)) < 1e-12)
           AS gap_follows_its_formula
FROM runs JOIN dp_optimum USING (zone);

-- ============================================================================
-- SECTION 5: Long form - opt_wave_by, one row per order
-- ============================================================================

.print ''
.print '>>> SECTION 5: opt_wave_by, every member, both zones'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE waves AS
SELECT * FROM opt_wave_by('pick_orders', 'order_id', 'volume', 'priority', 1.0, group_col := 'zone',
                          algorithms := ['as_given', 'priority_first', 'priority_density', 'fewest_waves', 'best_of']);

.print 'The best_of pick list in the chilled zone:'
SELECT wave, list(item ORDER BY item) AS orders, list_sum(list(size ORDER BY item)) AS cart_m3,
       sum(priority) AS cart_priority
FROM waves WHERE zone = 'chilled' AND model_id = 'best_of' GROUP BY wave ORDER BY wave;

-- Every order lands in exactly one wave per member, and each cart fits when summed in
-- order_id order (the item_col order the macro documents).
SELECT bool_and(n_rows = n_orders AND n_distinct = n_orders) AS every_order_in_one_wave,
       bool_and(fits) AS every_cart_fits_in_item_order
FROM (SELECT zone, model_id, count(*) AS n_rows, count(DISTINCT item) AS n_distinct,
             (SELECT count(*) FROM pick_orders p WHERE p.zone = w.zone) AS n_orders,
             bool_and(load_ok) AS fits
      FROM (SELECT zone, model_id, item,
                   list_sum(list(size ORDER BY item) OVER (PARTITION BY zone, model_id, wave)) <= capacity AS load_ok
            FROM waves) w
      GROUP BY zone, model_id);

SELECT bool_and(abs(l.awv - r.r.avg_weighted_wave) < 1e-12) AS long_form_matches_scalar_members
FROM (SELECT zone, model_id, sum(wave * priority) / sum(priority) AS awv FROM waves GROUP BY ALL) l
JOIN runs r ON r.zone = l.zone AND r.algo = l.model_id;

-- ============================================================================
-- SECTION 6: Compare every member - opt_wave_objectives_by
-- ============================================================================

.print ''
.print '>>> SECTION 6: opt_wave_objectives_by'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE objectives AS
SELECT * FROM opt_wave_objectives_by('pick_orders', 'order_id', 'volume', 'priority', 1.0, group_col := 'zone',
                                     algorithms := ['as_given', 'priority_first', 'priority_density', 'fewest_waves', 'best_of']);

PIVOT (SELECT zone, model_id, metric, round(value, 4) AS value FROM objectives)
ON metric USING any_value(value) ORDER BY zone, avg_weighted_wave DESC;

SELECT bool_and(value >= optimum - 1e-12) FILTER (WHERE metric = 'avg_weighted_wave') AS nothing_below_the_proven_optimum,
       bool_and(value = 0) FILTER (WHERE metric = 'proven_optimal') AS proven_optimal_is_never_claimed,
       bool_and(value = 4) FILTER (WHERE metric = 'waves_used' AND model_id = 'fewest_waves') AS fewest_waves_uses_4_carts
FROM objectives JOIN dp_optimum USING (zone);

-- ============================================================================
-- SECTION 7: Why the capacity check sums in item order
-- ============================================================================
-- Chilled orders 2001..2004 hold 0.4, 0.2, 0.3 and 0.1 m3: exactly 1.0 on paper. In
-- doubles, summed in order_id order they come to 1.0000000000000002 and do NOT fit one
-- cart under the documented rule; summed smallest first they come to exactly 1.0. A
-- checker using an unordered SQL sum() has no defined order and could pass a cart the
-- rule rejects, so every check here uses list_sum in item order. (as_given, which
-- fills carts in order_id order, starts a new cart at order 2004 for this reason.)

.print ''
.print '>>> SECTION 7: Floating point and the ordered sum'
.print '-----------------------------------------------------------------------------'

SELECT list_sum([0.4, 0.2, 0.3, 0.1]::DOUBLE[]) AS in_order_id_order, list_sum([0.1, 0.2, 0.3, 0.4]::DOUBLE[]) AS smallest_first;

SELECT list_sum([0.4, 0.2, 0.3, 0.1]::DOUBLE[]) > 1.0 AS order_id_sum_exceeds_the_cart,
       list_sum([0.1, 0.2, 0.3, 0.4]::DOUBLE[]) <= 1.0 AS smallest_first_sum_fits,
       NOT EXISTS (SELECT 1 FROM fitting_carts WHERE zone = 'chilled' AND mask = 15) AS dp_does_not_count_it_as_a_cart,
       NOT EXISTS (SELECT 1 FROM runs WHERE zone = 'chilled'
                   AND r.wave[1] = r.wave[2] AND r.wave[2] = r.wave[3] AND r.wave[3] = r.wave[4]) AS no_member_puts_them_together;

.print ''
.print '============================================================================='
.print 'WAVES EXAMPLES COMPLETE'
.print '============================================================================='
