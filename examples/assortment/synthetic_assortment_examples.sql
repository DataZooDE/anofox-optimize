-- ============================================================================
-- Assortment Examples - Synthetic Data
-- ============================================================================
-- Business case: a grocery category manager decides which products get a slot
-- on a shelf with too few slots. Shoppers who do not find their product may buy
-- a substitute, and WHERE that demand goes decides the shelf:
--
--   'cannibalize' - the listed products eat each other's demand: shelving four
--                   near-identical yoghurts wastes slots;
--   'recapture'   - the products we DELIST hand their demand to the survivors:
--                   a high-margin, low-volume dessert is worth a slot as a sink.
--
-- The data cannot say which economics is meant, so every opt_assortment_* call
-- takes demand_on_delist as a REQUIRED argument with no default. This script
-- shows why: the two models want different shelves, and optimizing the wrong
-- one scores BELOW the plain top-(margin*demand) ranking (the failure AGENTS.md
-- records from a live search).
--
-- Store 1: the chilled shelf of test/sql/usecase_assortment.test, 12 SKUs, 6 slots.
-- Store 2: an 8-SKU freezer with 3 slots, where local search beats greedy.
-- Every shelf is scored under both models in plain SQL (C(12,6) = 924 and
-- C(8,3) = 56 full shelves, plus the partial ones), without calling the extension.
--
-- Every query whose result row is made only of booleans is a CHECK: the
-- example fails if any of its columns is false.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/assortment/synthetic_assortment_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'ASSORTMENT EXAMPLES - opt_assortment_*'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The products and where their demand goes
-- ============================================================================

.print ''
.print '>>> SECTION 1: A chilled shelf (12 SKUs, 6 slots) and a freezer (8 SKUs, 3 slots)'
.print '-----------------------------------------------------------------------------'

-- Chilled: four Greek yoghurts (GY), four milks (MK) and four premium desserts (PR).
-- Yoghurts and milks sell in volume at a thin margin; desserts sell little at a fat one.
CREATE OR REPLACE TABLE chilled AS SELECT * FROM (VALUES
    ('GY1', 1.00, 220.0), ('GY2', 1.10, 200.0), ('GY3', 0.95, 190.0), ('GY4', 1.05, 180.0),
    ('MK1', 0.50, 320.0), ('MK2', 0.45, 300.0), ('MK3', 0.55, 280.0), ('MK4', 0.50, 260.0),
    ('PR1', 3.20,  25.0), ('PR2', 3.00,  30.0), ('PR3', 2.80,  35.0), ('PR4', 2.60,  40.0)
) t(sku, margin, demand);

-- value = the fraction of from_id's demand that moves to to_id: 0.2 to each sibling in
-- the yoghurt and milk aisles, yoghurt g -> dessert g 0.3, milk g -> dessert g 0.2,
-- dessert g -> yoghurt g 0.1.
CREATE OR REPLACE TABLE chilled_subst AS
SELECT from_id, to_id, value FROM (
    SELECT a.sku AS from_id, b.sku AS to_id, CASE
        WHEN left(a.sku, 2) = left(b.sku, 2) AND left(a.sku, 2) IN ('GY', 'MK') AND a.sku <> b.sku THEN 0.2
        WHEN right(a.sku, 1) = right(b.sku, 1) AND left(a.sku, 2) = 'GY' AND left(b.sku, 2) = 'PR' THEN 0.3
        WHEN right(a.sku, 1) = right(b.sku, 1) AND left(a.sku, 2) = 'MK' AND left(b.sku, 2) = 'PR' THEN 0.2
        WHEN right(a.sku, 1) = right(b.sku, 1) AND left(a.sku, 2) = 'PR' AND left(b.sku, 2) = 'GY' THEN 0.1
    END AS value
    FROM chilled a, chilled b) WHERE value IS NOT NULL;

-- Freezer: eight ice creams F1..F8.
CREATE OR REPLACE TABLE freezer AS SELECT * FROM (VALUES
    ('F1', 4.0, 175.0), ('F2', 1.3, 192.0), ('F3', 2.6, 243.0), ('F4', 3.9, 28.0),
    ('F5', 1.2, 147.0), ('F6', 2.5, 300.0), ('F7', 3.8, 187.0), ('F8', 1.1, 108.0)
) t(sku, margin, demand);
CREATE OR REPLACE TABLE freezer_subst AS SELECT * FROM (VALUES
    ('F1', 'F2', 0.3), ('F1', 'F6', 0.1), ('F2', 'F1', 0.2), ('F2', 'F5', 0.5), ('F2', 'F6', 0.2),
    ('F3', 'F4', 0.4), ('F3', 'F5', 0.1), ('F3', 'F6', 0.3), ('F4', 'F1', 0.4), ('F4', 'F2', 0.1),
    ('F4', 'F3', 0.3), ('F4', 'F5', 0.2), ('F4', 'F6', 0.4), ('F4', 'F7', 0.1), ('F4', 'F8', 0.3),
    ('F5', 'F6', 0.5), ('F5', 'F7', 0.2), ('F5', 'F8', 0.4), ('F6', 'F1', 0.1), ('F6', 'F2', 0.3),
    ('F6', 'F7', 0.3), ('F7', 'F3', 0.1), ('F7', 'F6', 0.2), ('F8', 'F1', 0.3), ('F8', 'F4', 0.4),
    ('F8', 'F6', 0.3)) t(from_id, to_id, value);

-- Both stores in one shape: item i (0-based, sku order) and the full matrix v[from][to].
CREATE OR REPLACE TABLE store_items AS
SELECT store, shelf, (row_number() OVER (PARTITION BY store ORDER BY sku) - 1)::BIGINT AS i, sku, margin::DOUBLE AS margin,
       demand::DOUBLE AS demand
FROM (SELECT 'chilled' AS store, 6 AS shelf, * FROM chilled UNION ALL SELECT 'freezer', 3, * FROM freezer);

CREATE OR REPLACE TABLE store_subst AS
SELECT a.store, a.i AS fi, b.i AS ti, coalesce(x.value, 0.0)::DOUBLE AS v
FROM store_items a JOIN store_items b ON a.store = b.store
LEFT JOIN (SELECT * FROM chilled_subst UNION ALL SELECT * FROM freezer_subst) x ON x.from_id = a.sku AND x.to_id = b.sku;

-- The scalar inputs: margins, demands and the substitution matrix flattened ROW-MAJOR
-- (substitution[j*n+i] = the fraction of product j's demand that moves to product i).
CREATE OR REPLACE TABLE store_inputs AS
SELECT store, any_value(shelf)::BIGINT AS shelf, count(*)::BIGINT AS n,
       list(sku ORDER BY i) AS skus, list(margin ORDER BY i) AS m, list(demand ORDER BY i) AS d,
       (SELECT list(v ORDER BY fi, ti) FROM store_subst s WHERE s.store = i.store) AS s
FROM store_items i GROUP BY store;

SELECT store, n AS products, shelf AS slots, skus FROM store_inputs ORDER BY store;

-- ============================================================================
-- SECTION 2: Every shelf, scored under both models in SQL
-- ============================================================================
--   cannibalize: sum over listed i of margin_i * max(0, demand_i - sum over listed j<>i of v[j][i] * demand_j)
--   recapture:   sum over listed i of margin_i * demand_i
--              + sum over delisted j, listed i of demand_j * v[j][i] * margin_i

.print ''
.print '>>> SECTION 2: Enumerate every shelf of at most the slot count'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE scored AS
WITH sh AS (SELECT store, range AS mask FROM store_inputs, range(0, 1 << n) WHERE bit_count(range) <= shelf),
     listed AS (SELECT sh.mask, it.* FROM sh JOIN store_items it ON it.store = sh.store AND (sh.mask >> it.i) & 1 = 1),
     delisted AS (SELECT sh.mask, it.* FROM sh JOIN store_items it ON it.store = sh.store AND (sh.mask >> it.i) & 1 = 0),
     lost AS (SELECT a.store, a.mask, a.i, sum(sv.v * b.demand) AS lost
              FROM listed a JOIN listed b ON a.store = b.store AND a.mask = b.mask AND a.i <> b.i
              JOIN store_subst sv ON sv.store = a.store AND sv.fi = b.i AND sv.ti = a.i
              GROUP BY a.store, a.mask, a.i),
     cann AS (SELECT a.store, a.mask, sum(a.margin * greatest(0, a.demand - coalesce(lost.lost, 0))) AS c
              FROM listed a LEFT JOIN lost ON lost.store = a.store AND lost.mask = a.mask AND lost.i = a.i
              GROUP BY a.store, a.mask),
     recap AS (SELECT store, mask, sum(x) AS r FROM (
                  SELECT store, mask, margin * demand AS x FROM listed
                  UNION ALL SELECT u.store, u.mask, u.demand * sv.v * l.margin
                  FROM delisted u JOIN listed l ON u.store = l.store AND u.mask = l.mask
                  JOIN store_subst sv ON sv.store = u.store AND sv.fi = u.i AND sv.ti = l.i)
               GROUP BY store, mask)
SELECT store, mask, bit_count(mask) AS slots_used, round(c, 6) AS cannibalize, round(r, 6) AS recapture
FROM cann JOIN recap USING (store, mask);

CREATE OR REPLACE MACRO shelf_of(st, msk) AS
    (SELECT list(sku ORDER BY i) FROM store_items WHERE store = st AND (msk >> i) & 1 = 1);
CREATE OR REPLACE MACRO mask_of(listed) AS
    list_sum(list_transform(listed, lambda x, k: CASE WHEN x THEN (1::BIGINT << (k - 1)) ELSE 0 END));

CREATE OR REPLACE TABLE optimum AS
SELECT store, 'cannibalize' AS model, max(cannibalize) AS best, arg_max(mask, cannibalize) AS best_mask FROM scored GROUP BY store
UNION ALL
SELECT store, 'recapture', max(recapture), arg_max(mask, recapture) FROM scored GROUP BY store;

SELECT store, model, best AS optimum, shelf_of(store, best_mask) AS optimal_shelf FROM optimum ORDER BY store, model;

SELECT count(*) FILTER (WHERE store = 'chilled' AND slots_used = 6) = 924 AS all_924_full_chilled_shelves_scored,
       count(*) FILTER (WHERE store = 'freezer' AND slots_used = 3) = 56 AS all_56_full_freezer_shelves_scored,
       (SELECT best FROM optimum WHERE store = 'chilled' AND model = 'cannibalize') = 789.8 AS chilled_cannibalize_optimum_is_789_8,
       (SELECT best FROM optimum WHERE store = 'chilled' AND model = 'recapture') = 2010.7 AS chilled_recapture_optimum_is_2010_7
FROM scored;

-- The two models want different shelves: two of each volume aisle and two desserts
-- under cannibalize, every dessert as a demand sink under recapture.
SELECT (SELECT best_mask FROM optimum WHERE store = 'chilled' AND model = 'cannibalize')
       <> (SELECT best_mask FROM optimum WHERE store = 'chilled' AND model = 'recapture') AS the_two_models_pick_different_shelves;

-- ============================================================================
-- SECTION 3: Every member under both models (scalar calls)
-- ============================================================================

.print ''
.print '>>> SECTION 3: top_margin, greedy_marginal, local_search, best_of x two models'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE runs AS
SELECT store, shelf, n, model, algo, r
FROM store_inputs, (VALUES ('cannibalize'), ('recapture')) mo(model), LATERAL (
    SELECT * FROM (VALUES
        ('top_margin',      opt_assortment_top_margin(m, d, s, shelf, model)),
        ('greedy_marginal', opt_assortment_greedy_marginal(m, d, s, shelf, model)),
        ('local_search',    opt_assortment_local_search(m, d, s, shelf, model)),
        ('best_of',         opt_assortment_best_of(m, d, s, shelf, model))) v(algo, r));

SELECT store, model, algo, round(r.captured_margin, 3) AS captured_margin, shelf_of(store, mask_of(r.listed)) AS shelf
FROM runs ORDER BY store, model, r.captured_margin, algo;

-- Feasibility: one flag per product, at most the slot count listed (counted with an
-- ordered list_sum), the model echoed, and captured_margin equal to the SQL score of
-- the returned shelf under the model asked for.
SELECT bool_and(len(r.listed) = n) AS one_flag_per_product,
       bool_and(list_sum(list_transform(r.listed, lambda x: x::INTEGER)) <= shelf) AS never_more_than_the_slots,
       bool_and(r.demand_on_delist = model) AS model_echoed,
       bool_and(abs(round(r.captured_margin, 6) - CASE model WHEN 'cannibalize' THEN sc.cannibalize ELSE sc.recapture END) < 1e-6)
           AS captured_margin_matches_sql_score
FROM runs JOIN scored sc ON sc.store = runs.store AND sc.mask = mask_of(r.listed);

-- best_of finds every enumerated optimum, and no member claims more.
SELECT bool_and(abs(r.captured_margin - o.best) < 1e-6) FILTER (WHERE algo = 'best_of') AS best_of_matches_enumerated_optimum,
       bool_and(r.captured_margin <= o.best + 1e-6) AS no_member_beats_the_optimum
FROM runs JOIN optimum o ON o.store = runs.store AND o.model = runs.model;

-- The obvious ranking, top margin*demand, is the weak member: on the chilled shelf it
-- captures 574.4 of 789.8 and 1254.425 of 2010.7, at least 15% short under either model.
SELECT bool_and(r.captured_margin <= 0.85 * o.best) AS top_margin_at_least_15_pct_short_on_chilled,
       bool_and(round(r.captured_margin, 6) = CASE runs.model WHEN 'cannibalize' THEN 574.4 ELSE 1254.425 END)
           AS top_margin_scores_574_4_and_1254_425
FROM runs JOIN optimum o ON o.store = runs.store AND o.model = runs.model
WHERE runs.store = 'chilled' AND algo = 'top_margin';

-- ============================================================================
-- SECTION 4: Optimizing the wrong model is worse than not optimizing
-- ============================================================================
-- The shelf best_of picks for 'recapture', judged as cannibalization, captures 508.8 -
-- less than top_margin's 574.4. The shelf it picks for 'cannibalize', judged as
-- recapture, leaves 10.8% on the table.

.print ''
.print '>>> SECTION 4: The right shelf for the wrong question'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE crossed AS
SELECT runs.model AS optimized_for, sc.cannibalize AS judged_as_cannibalize, sc.recapture AS judged_as_recapture
FROM runs JOIN scored sc ON sc.store = runs.store AND sc.mask = mask_of(r.listed)
WHERE runs.store = 'chilled' AND algo = 'best_of';

SELECT * FROM crossed ORDER BY optimized_for;

SELECT (SELECT judged_as_cannibalize FROM crossed WHERE optimized_for = 'recapture')
         < (SELECT r.captured_margin FROM runs WHERE store = 'chilled' AND model = 'cannibalize' AND algo = 'top_margin')
           AS wrong_model_scores_below_top_margin_ranking,
       (SELECT judged_as_cannibalize FROM crossed WHERE optimized_for = 'recapture') = 508.8 AS wrong_model_shelf_scores_508_8,
       (SELECT judged_as_recapture FROM crossed WHERE optimized_for = 'cannibalize')
         < (SELECT best FROM optimum WHERE store = 'chilled' AND model = 'recapture') AS other_direction_also_loses;

-- ============================================================================
-- SECTION 5: The freezer - where the swap step matters
-- ============================================================================

.print ''
.print '>>> SECTION 5: Freezer, 3 slots: greedy stops at a worse shelf'
.print '-----------------------------------------------------------------------------'

SELECT max(r.captured_margin) FILTER (algo = 'local_search') > max(r.captured_margin) FILTER (algo = 'greedy_marginal') + 200
           AS local_search_beats_greedy_by_over_200,
       abs(max(r.captured_margin) FILTER (algo = 'local_search') - any_value(o.best)) < 1e-6 AS local_search_reaches_the_optimum,
       max(r.captured_margin) FILTER (algo = 'greedy_marginal') > max(r.captured_margin) FILTER (algo = 'top_margin')
           AS greedy_still_beats_top_margin
FROM runs JOIN optimum o ON o.store = runs.store AND o.model = runs.model
WHERE runs.store = 'freezer' AND runs.model = 'cannibalize';

-- ============================================================================
-- SECTION 6: Reading the certificate
-- ============================================================================
-- No assortment member proves optimality or computes a bound: guarantee is always
-- 'heuristic' and bound and gap are NULL, even when the shelf is optimal (as here).
-- Enumeration, as above, is the only proof for a small shelf.

.print ''
.print '>>> SECTION 6: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT DISTINCT r.guarantee, r.bound, r.gap FROM runs;

SELECT bool_and(r.guarantee = 'heuristic') AS always_heuristic,
       bool_and(r.bound IS NULL AND r.gap IS NULL) AS no_bound_and_no_gap
FROM runs;

-- ============================================================================
-- SECTION 7: Long form - opt_assortment_by, one row per product
-- ============================================================================

.print ''
.print '>>> SECTION 7: opt_assortment_by on the chilled tables, both models'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE shelves AS
SELECT * FROM opt_assortment_by('chilled', 'sku', 'margin', 'demand', 'chilled_subst', 6,
                                demand_on_delist := 'cannibalize',
                                algorithms := ['top_margin', 'greedy_marginal', 'local_search', 'best_of'])
UNION ALL
SELECT * FROM opt_assortment_by('chilled', 'sku', 'margin', 'demand', 'chilled_subst', 6,
                                demand_on_delist := 'recapture',
                                algorithms := ['top_margin', 'greedy_marginal', 'local_search', 'best_of']);

SELECT demand_on_delist, model_id, list(item ORDER BY item) FILTER (WHERE listed) AS shelf
FROM shelves GROUP BY ALL ORDER BY demand_on_delist, model_id;

SELECT bool_and(n_rows = 12 AND n_listed <= 6) AS twelve_rows_at_most_six_listed,
       bool_and(model_ok) AS model_echoed_on_every_row,
       bool_and(same_as_scalar) AS long_form_lists_the_scalar_shelf
FROM (SELECT sh.demand_on_delist, sh.model_id, count(*) AS n_rows, count(*) FILTER (WHERE listed) AS n_listed,
             bool_and(sh.demand_on_delist IN ('cannibalize', 'recapture')) AS model_ok,
             list(item ORDER BY item) FILTER (WHERE listed) = any_value(shelf_of('chilled', mask_of(r.listed))) AS same_as_scalar
      FROM shelves sh JOIN runs ON runs.store = 'chilled' AND runs.model = sh.demand_on_delist AND runs.algo = sh.model_id
      GROUP BY sh.demand_on_delist, sh.model_id);

-- ============================================================================
-- SECTION 8: Compare every member - opt_assortment_objectives_by
-- ============================================================================

.print ''
.print '>>> SECTION 8: opt_assortment_objectives_by, both models'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE objectives AS
SELECT 'cannibalize' AS model, * FROM opt_assortment_objectives_by('chilled', 'sku', 'margin', 'demand', 'chilled_subst', 6,
        demand_on_delist := 'cannibalize', algorithms := ['top_margin', 'greedy_marginal', 'local_search', 'best_of'])
UNION ALL
SELECT 'recapture', * FROM opt_assortment_objectives_by('chilled', 'sku', 'margin', 'demand', 'chilled_subst', 6,
        demand_on_delist := 'recapture', algorithms := ['top_margin', 'greedy_marginal', 'local_search', 'best_of']);

PIVOT (SELECT model, model_id, metric, round(value, 3) AS value FROM objectives)
ON metric USING any_value(value) ORDER BY model, captured_margin;

SELECT bool_and(abs(value - o.best) < 1e-6) FILTER (WHERE model_id = 'best_of' AND metric = 'captured_margin')
           AS best_of_optimal_under_both_models,
       bool_and(value < 0.85 * o.best) FILTER (WHERE model_id = 'top_margin' AND metric = 'captured_margin')
           AS top_margin_far_below_under_both,
       bool_and(value = 0) FILTER (WHERE metric = 'proven_optimal') AS proven_optimal_never_claimed
FROM objectives JOIN optimum o ON o.store = 'chilled' AND o.model = objectives.model;

.print ''
.print '============================================================================='
.print 'ASSORTMENT EXAMPLES COMPLETE'
.print '============================================================================='
