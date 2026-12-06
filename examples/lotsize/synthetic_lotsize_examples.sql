-- ============================================================================
-- Lot Sizing Examples - Synthetic Data
-- ============================================================================
-- Business cases: how much of each item to make in each period, against a
-- capacity per resource and period (the MRP / S&OP supply decision).
--   1. A bakery: bread, cake and rolls, 6 days, one oven that runs only 60
--      minutes on day 3 (a maintenance window). Trays of 10, setup minutes.
--   2. A minimum batch: a supplier that will not run fewer than 30 units.
--   3. A bicycle built from a frame and two wheels (a BOM, dependent demand),
--      with a wheel shop that caps how many bicycles can be made at once.
--   4. Two-stage demand scenarios (sample average approximation): production is
--      fixed now, demand timing is uncertain, late delivery costs money.
--
-- Every optimum below is proven in plain SQL (a dynamic program over tray
-- inventories, and enumerations of every plan), never by trusting
-- opt_lotsize_exact. A query whose row is made only of booleans is a check:
-- every column must be true.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/lotsize/synthetic_lotsize_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'LOT SIZING EXAMPLES - setups vs holding, under capacity'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The bakery
-- ============================================================================
-- A bake run costs a setup (cleaning, heating) and takes setup minutes of oven
-- time; a loaf takes one oven minute. Lots are whole trays of 10. Day 3's 60
-- minutes cannot bake day 3's 90 units, so some must be baked ahead and held.

.print ''
.print '>>> SECTION 1: Bakery - 3 items x 6 days, one oven (60 minutes on day 3)'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE bakery_demand AS SELECT * FROM (VALUES
 ('bread', 1, 30.0), ('bread', 2, 20.0), ('bread', 3, 40.0), ('bread', 4, 20.0), ('bread', 5, 30.0), ('bread', 6, 20.0),
 ('cake',  1, 10.0), ('cake',  2, 10.0), ('cake',  3, 20.0), ('cake',  4, 10.0), ('cake',  5, 10.0), ('cake',  6, 10.0),
 ('rolls', 1, 20.0), ('rolls', 2, 20.0), ('rolls', 3, 30.0), ('rolls', 4, 10.0), ('rolls', 5, 20.0), ('rolls', 6, 20.0))
 t(item, period, qty);

CREATE OR REPLACE TABLE bakery_items AS SELECT * FROM (VALUES
 ('bread', 0.5, 60.0, 20.0, 10.0), ('cake', 1.0, 80.0, 25.0, 10.0), ('rolls', 0.4, 50.0, 15.0, 10.0))
 t(item, holding_cost, setup_cost, setup_time, lot_multiple);

CREATE OR REPLACE TABLE bakery_usage AS SELECT item, 'oven' AS resource, 1.0 AS time_per_unit FROM bakery_items;

CREATE OR REPLACE TABLE bakery_capacity AS
SELECT 'oven' AS resource, p AS period, CASE WHEN p = 3 THEN 60.0 ELSE 140.0 END AS available FROM range(1, 7) r(p);

SELECT item, list(qty ORDER BY period) AS demand_by_day FROM bakery_demand GROUP BY item ORDER BY item;

-- ============================================================================
-- SECTION 2: The bakery optimum, proven independently
-- ============================================================================
-- A dynamic program over the tray inventories after each day. A day's decision
-- is the trays of each item to bake; it is allowed when every stock stays >= 0,
-- the oven load (loaves + setup minutes of each item baked) fits the day, and no
-- stock exceeds what is still due later (more could be cut at no extra cost,
-- since holding is positive). The minimum on day 6 is the optimum over EVERY
-- plan in whole trays - not only zero-inventory plans.

.print ''
.print '>>> SECTION 2: Bakery optimum by a dynamic program over tray inventories'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE bk_step AS
SELECT t, item, need, coalesce(sum(need) OVER (PARTITION BY item ORDER BY t DESC
                                              ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING), 0) AS later,
       lot, h, k, st, u, cap
FROM (SELECT d.period AS t, d.item, (d.qty / i.lot_multiple)::INT AS need, i.lot_multiple AS lot,
             i.holding_cost AS h, i.setup_cost AS k, i.setup_time AS st, us.time_per_unit AS u, c.available AS cap
      FROM bakery_demand d JOIN bakery_items i USING (item) JOIN bakery_usage us USING (item)
      JOIN bakery_capacity c ON c.period = d.period);

CREATE OR REPLACE MACRO bk_bake(s_inv, item_, t_) AS TABLE
SELECT x, s_inv + x - need AS inv, CASE WHEN x > 0 THEN k ELSE 0 END + h * lot * (s_inv + x - need) AS cost,
       u * lot * x + CASE WHEN x > 0 THEN st ELSE 0 END AS load, cap
FROM bk_step, range(0, 40) xs(x)
WHERE item = item_ AND t = t_ AND s_inv + x >= need AND s_inv + x - need <= later;

CREATE OR REPLACE TABLE bk_dp(t INT, b INT, c INT, r INT, cost DOUBLE);
INSERT INTO bk_dp VALUES (0, 0, 0, 0, 0);

-- One stage per day, unrolled.
INSERT INTO bk_dp SELECT 1, b.inv, c.inv, r.inv, min(s.cost + b.cost + c.cost + r.cost)
FROM bk_dp s, LATERAL bk_bake(s.b, 'bread', 1) b, LATERAL bk_bake(s.c, 'cake', 1) c, LATERAL bk_bake(s.r, 'rolls', 1) r
WHERE s.t = 0 AND b.load + c.load + r.load <= b.cap GROUP BY ALL;
INSERT INTO bk_dp SELECT 2, b.inv, c.inv, r.inv, min(s.cost + b.cost + c.cost + r.cost)
FROM bk_dp s, LATERAL bk_bake(s.b, 'bread', 2) b, LATERAL bk_bake(s.c, 'cake', 2) c, LATERAL bk_bake(s.r, 'rolls', 2) r
WHERE s.t = 1 AND b.load + c.load + r.load <= b.cap GROUP BY ALL;
INSERT INTO bk_dp SELECT 3, b.inv, c.inv, r.inv, min(s.cost + b.cost + c.cost + r.cost)
FROM bk_dp s, LATERAL bk_bake(s.b, 'bread', 3) b, LATERAL bk_bake(s.c, 'cake', 3) c, LATERAL bk_bake(s.r, 'rolls', 3) r
WHERE s.t = 2 AND b.load + c.load + r.load <= b.cap GROUP BY ALL;
INSERT INTO bk_dp SELECT 4, b.inv, c.inv, r.inv, min(s.cost + b.cost + c.cost + r.cost)
FROM bk_dp s, LATERAL bk_bake(s.b, 'bread', 4) b, LATERAL bk_bake(s.c, 'cake', 4) c, LATERAL bk_bake(s.r, 'rolls', 4) r
WHERE s.t = 3 AND b.load + c.load + r.load <= b.cap GROUP BY ALL;
INSERT INTO bk_dp SELECT 5, b.inv, c.inv, r.inv, min(s.cost + b.cost + c.cost + r.cost)
FROM bk_dp s, LATERAL bk_bake(s.b, 'bread', 5) b, LATERAL bk_bake(s.c, 'cake', 5) c, LATERAL bk_bake(s.r, 'rolls', 5) r
WHERE s.t = 4 AND b.load + c.load + r.load <= b.cap GROUP BY ALL;
INSERT INTO bk_dp SELECT 6, b.inv, c.inv, r.inv, min(s.cost + b.cost + c.cost + r.cost)
FROM bk_dp s, LATERAL bk_bake(s.b, 'bread', 6) b, LATERAL bk_bake(s.c, 'cake', 6) c, LATERAL bk_bake(s.r, 'rolls', 6) r
WHERE s.t = 5 AND b.load + c.load + r.load <= b.cap GROUP BY ALL;

CREATE OR REPLACE TABLE bakery_optimum AS SELECT min(cost) AS optimum FROM bk_dp WHERE t = 6;

SELECT optimum AS dp_optimum_cost FROM bakery_optimum;

SELECT optimum = 693.0 AS bakery_dp_optimum_is_693 FROM bakery_optimum;

-- ============================================================================
-- SECTION 3: Scalar calls - every member on the same arrays
-- ============================================================================
-- demand[scenario][item][period], items[i] (a struct), usage[item][resource],
-- capacity[resource][period], bom (here []). Items in id order: bread, cake, rolls.

.print ''
.print '>>> SECTION 3: Scalar member calls (lot_for_lot, silver_meal_capacitated, exact, best_of)'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE bakery_arrays AS
SELECT
    [(SELECT list(d ORDER BY item) FROM (SELECT item, list(qty ORDER BY period) AS d FROM bakery_demand GROUP BY item))]
        AS demand,
    (SELECT list({'holding_cost': holding_cost, 'setup_cost': setup_cost, 'setup_time': setup_time,
                  'min_lot': NULL::DOUBLE, 'max_lot': NULL::DOUBLE, 'lot_multiple': lot_multiple,
                  'initial_inventory': NULL::DOUBLE, 'backlog_cost': NULL::DOUBLE} ORDER BY item) FROM bakery_items)
        AS items,
    (SELECT list([time_per_unit] ORDER BY item) FROM bakery_usage) AS usage,
    [(SELECT list(available ORDER BY period) FROM bakery_capacity)] AS capacity;

CREATE OR REPLACE TABLE bakery_solved AS
SELECT m AS member,
       CASE m WHEN 'lot_for_lot'             THEN opt_lotsize_lot_for_lot(demand, items, usage, capacity, [])
              WHEN 'silver_meal_capacitated' THEN opt_lotsize_silver_meal_capacitated(demand, items, usage, capacity, [])
              WHEN 'exact'                   THEN opt_lotsize_exact(demand, items, usage, capacity, [])
              ELSE                                opt_lotsize_best_of(demand, items, usage, capacity, []) END AS r
FROM bakery_arrays, (VALUES ('lot_for_lot'), ('silver_meal_capacitated'), ('exact'), ('best_of')) t(m);

SELECT member, r.total_cost, r.setup_cost, r.holding_cost, r.status, r.guarantee, round(r.bound, 2) AS bound,
       round(r.gap, 4) AS gap
FROM bakery_solved ORDER BY r.total_cost DESC, member;

SELECT member, r.production[1] AS bread, r.production[2] AS cake, r.production[3] AS rolls
FROM bakery_solved WHERE member IN ('lot_for_lot', 'exact') ORDER BY member;

.print ''
.print 'Spread: exact and best_of reach the DP optimum; lot_for_lot is >= 20% worse'

SELECT
    (SELECT r.total_cost FROM bakery_solved WHERE member = 'exact')   = optimum AS exact_matches_dp_optimum,
    (SELECT r.total_cost FROM bakery_solved WHERE member = 'best_of') = optimum AS best_of_matches_dp_optimum,
    (SELECT r.total_cost FROM bakery_solved WHERE member = 'lot_for_lot') >= 1.2 * optimum
                                                                                AS lot_for_lot_at_least_20pct_worse,
    (SELECT r.total_cost FROM bakery_solved WHERE member = 'silver_meal_capacitated') > optimum
                                                                                AS silver_meal_above_optimum,
    (SELECT min(r.total_cost) FROM bakery_solved) = optimum                     AS no_member_beats_the_optimum,
    (SELECT list(r.total_cost ORDER BY member) FROM bakery_solved) = [693.0, 693.0, 1050.0, 761.0]
                                                                                AS spread_is_693_693_1050_761
FROM bakery_optimum;

-- ============================================================================
-- SECTION 4: From tables - opt_lotsize_by, and every plan checked
-- ============================================================================
-- The plan schema: one row per item and period. The family derives inventory
-- from the plan; we recheck it, the oven per day (loaves + setup minutes,
-- summed in item order with list_sum in doubles, no tolerance) and the trays.

.print ''
.print '>>> SECTION 4: Long form with opt_lotsize_by, checked row by row'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE bakery_plan AS
SELECT * FROM opt_lotsize_by('bakery_demand', 'bakery_items', 'bakery_usage', 'bakery_capacity',
                             algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

SELECT model_id, item, list(production ORDER BY period) AS production, list(inventory ORDER BY period) AS inventory
FROM bakery_plan WHERE model_id = 'exact' GROUP BY ALL ORDER BY item;

CREATE OR REPLACE TABLE bakery_load AS
SELECT p.model_id, p.period, u.resource,
       list_sum(list(u.time_per_unit * p.production + CASE WHEN p.setup THEN i.setup_time ELSE 0 END
                     ORDER BY p.item)) AS load,
       any_value(c.available) AS available
FROM bakery_plan p JOIN bakery_items i USING (item) JOIN bakery_usage u USING (item)
JOIN bakery_capacity c ON c.resource = u.resource AND c.period = p.period
GROUP BY ALL;

SELECT bool_and(load <= available) AS oven_load_within_capacity_every_day_every_member
FROM bakery_load;

SELECT
    bool_and(inventory = before + production - demand) AS inventory_balance_per_item_and_period,
    bool_and(inventory >= 0 AND backlog = 0)            AS no_shortage_no_backlog,
    bool_and(production % 10 = 0)                        AS lots_are_whole_trays_of_10,
    bool_and(setup = (production > 0))                   AS a_lot_means_a_setup,
    bool_and(status IN ('optimal', 'feasible'))          AS every_member_found_a_plan
FROM (SELECT *, coalesce(lag(inventory) OVER (PARTITION BY model_id, item ORDER BY period), 0) AS before
      FROM bakery_plan);

SELECT sum(inventory) > 0 AS optimum_bakes_ahead_of_the_short_day
FROM bakery_plan WHERE model_id = 'exact' AND period = 2;

-- ============================================================================
-- SECTION 5: The certificate (guarantee, bound, gap)
-- ============================================================================
-- Lot sizing minimizes, so bound is a LOWER bound on the cost: for exact it is
-- the proven optimum (gap 0), for a heuristic the LP relaxation, which is weak
-- for setups (a wide gap does not mean the plan is that far off).

.print ''
.print '>>> SECTION 5: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT
    bool_and(r.gap = 0 AND r.bound = r.total_cost AND r.status = 'optimal')
        FILTER (WHERE r.guarantee = 'exact')                                           AS exact_means_gap_zero_and_cost_equals_bound,
    bool_and(r.guarantee = 'exact') FILTER (WHERE member IN ('exact', 'best_of'))     AS exact_and_best_of_claim_exact,
    bool_and(r.guarantee = 'heuristic' AND r.bound <= optimum AND r.gap > 0)
        FILTER (WHERE member IN ('lot_for_lot', 'silver_meal_capacitated'))            AS heuristic_bound_is_a_valid_lower_bound,
    bool_and(abs(r.gap - abs(r.total_cost - r.bound) / greatest(abs(r.total_cost), 1)) < 1e-9)
                                                                                       AS gap_is_relative_distance_to_bound
FROM bakery_solved, bakery_optimum;

-- ============================================================================
-- SECTION 6: Utilization and capacity_dual
-- ============================================================================
-- utilization[resource][period] = load / capacity. capacity_dual is the cost
-- saved by one more oven minute in the LP with the setups FIXED at the plan: a
-- sensitivity of that LP, not of the integer problem. That LP fixes the lot
-- COUNTS too, so on a resource an item with a lot_multiple uses the dual is
-- NULL: the trays cannot move, and a 0 would read as free oven time.

.print ''
.print '>>> SECTION 6: Oven utilization and capacity dual per day'
.print '-----------------------------------------------------------------------------'

SELECT member, [round(x, 3) FOR x IN r.utilization[1]] AS oven_utilization_by_day,
       r.capacity_dual[1] AS oven_dual_by_day
FROM bakery_solved ORDER BY member;

SELECT
    bool_and(abs(s.r.utilization[1][l.period] - l.load / l.available) < 1e-12)  AS utilization_is_load_over_capacity,
    bool_and(s.r.utilization[1][l.period] <= 1)                                  AS utilization_never_above_one,
    bool_and(s.r.capacity_dual[1][l.period] IS NULL)                             AS trays_on_the_oven_give_a_null_dual
FROM bakery_solved s JOIN bakery_load l ON l.model_id = s.member;

-- Drop the trays and the dual is a number again. Shorten day 3 to 55
-- minutes: bread is baked on day 2 and held to day 4, and the dual of day 4 is
-- 1.0 (one more minute on day 4 saves two days of bread holding, 2 x 0.5).
-- Recheck it by its definition: re-solve with 141 and 142 minutes on day 4; the
-- setups stay the same, and the cost falls by the dual per minute.

CREATE OR REPLACE TABLE bakery_no_trays AS
SELECT demand,
       [struct_update(i, lot_multiple := NULL::DOUBLE) FOR i IN items] AS items,
       usage, c4,
       opt_lotsize_exact(demand, [struct_update(i, lot_multiple := NULL::DOUBLE) FOR i IN items], usage,
                         [[140.0, 140.0, 55.0, c4, 140.0, 140.0]], []) AS r
FROM bakery_arrays, (VALUES (140.0), (141.0), (142.0)) t(c4);

SELECT c4 AS oven_minutes_day_4, r.total_cost, r.capacity_dual[1] AS oven_dual_by_day,
       [round(x, 3) FOR x IN r.utilization[1]] AS oven_utilization_by_day
FROM bakery_no_trays ORDER BY c4;

SELECT
    (SELECT r.capacity_dual[1][4] FROM bakery_no_trays WHERE c4 = 140) = 1.0                AS day_4_dual_is_1,
    (SELECT r.total_cost FROM bakery_no_trays WHERE c4 = 140)
      - (SELECT r.total_cost FROM bakery_no_trays WHERE c4 = 141)
      = (SELECT r.capacity_dual[1][4] FROM bakery_no_trays WHERE c4 = 140)                  AS dual_equals_cost_saved_by_one_more_minute,
    (SELECT count(DISTINCT r.setup) FROM bakery_no_trays) = 1                                AS setups_unchanged_by_the_extra_minutes,
    (SELECT bool_and(r.capacity_dual[1][p] >= 0) FROM bakery_no_trays, range(1, 7) t(p)
     WHERE c4 = 140)                                                                         AS no_trays_dual_nonnegative,
    (SELECT bool_and(r.capacity_dual[1][p] = 0) FROM bakery_no_trays, range(1, 7) t(p)
     WHERE c4 = 140 AND r.utilization[1][p] < 1)                                             AS no_trays_idle_days_have_zero_dual;

-- ============================================================================
-- SECTION 7: min_lot - a supplier that will not run fewer than 30
-- ============================================================================
-- One item, 10 a period for 4 periods, setup 25, holding 2, trays of 10, a line
-- of 40. Without a minimum the best plan is two lots of 20 (cost 90). With
-- min_lot 30 every lot is 0 or at least 30: all 5^4 plans enumerated below.

.print ''
.print '>>> SECTION 7: Minimum lot size, proven by enumerating all 625 plans'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE batch_demand AS SELECT 'resin' AS item, p AS period, 10.0 AS qty FROM range(1, 5) r(p);
CREATE OR REPLACE TABLE batch_items AS
SELECT 'resin' AS item, 2.0 AS holding_cost, 25.0 AS setup_cost, 10.0 AS lot_multiple, ml AS min_lot
FROM (VALUES (30.0)) t(ml);
CREATE OR REPLACE TABLE batch_items_free AS SELECT * EXCLUDE (min_lot) FROM batch_items;
CREATE OR REPLACE TABLE batch_usage AS SELECT 'resin' AS item, 'line' AS resource, 1.0 AS time_per_unit;
CREATE OR REPLACE TABLE batch_capacity AS SELECT 'line' AS resource, p AS period, 40.0 AS available FROM range(1, 5) r(p);

CREATE OR REPLACE TABLE batch_enum AS
WITH lot AS (SELECT range::DOUBLE AS q FROM range(0, 50, 10)),
plan AS (SELECT a.q AS x1, b.q AS x2, c.q AS x3, d.q AS x4 FROM lot a, lot b, lot c, lot d)
SELECT [x1, x2, x3, x4] AS lots,
       25.0 * ((x1 > 0)::INT + (x2 > 0)::INT + (x3 > 0)::INT + (x4 > 0)::INT)
       + 2.0 * ((x1 - 10) + (x1 + x2 - 20) + (x1 + x2 + x3 - 30) + (x1 + x2 + x3 + x4 - 40)) AS cost,
       list_bool_and([x = 0 OR x >= 30 FOR x IN [x1, x2, x3, x4]]) AS meets_min_lot
FROM plan
WHERE x1 >= 10 AND x1 + x2 >= 20 AND x1 + x2 + x3 >= 30 AND x1 + x2 + x3 + x4 >= 40;

SELECT min(cost) AS optimum_without_min_lot, min(cost) FILTER (WHERE meets_min_lot) AS optimum_with_min_lot_30
FROM batch_enum;

CREATE OR REPLACE TABLE batch_plan AS
SELECT * FROM opt_lotsize_by('batch_demand', 'batch_items', 'batch_usage', 'batch_capacity',
                             algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

SELECT model_id, list(production ORDER BY period) AS lots, list(inventory ORDER BY period) AS inventory
FROM batch_plan GROUP BY model_id ORDER BY model_id;

SELECT
    bool_and(production = 0 OR production >= 30) AS every_lot_respects_min_lot_30,
    bool_and(production % 10 = 0)                AS every_lot_respects_lot_multiple_10,
    bool_and(production <= 40)                   AS every_lot_within_line_capacity
FROM batch_plan;

SELECT
    (SELECT value FROM opt_lotsize_objectives_by('batch_demand', 'batch_items', 'batch_usage', 'batch_capacity',
                                                 algorithms := ['exact']) WHERE metric = 'total_cost')
      = (SELECT min(cost) FILTER (WHERE meets_min_lot) FROM batch_enum) AS exact_matches_enumeration_with_min_lot,
    (SELECT value FROM opt_lotsize_objectives_by('batch_demand', 'batch_items_free', 'batch_usage', 'batch_capacity',
                                                 algorithms := ['exact']) WHERE metric = 'total_cost')
      = (SELECT min(cost) FROM batch_enum)                                AS exact_matches_enumeration_without_min_lot,
    (SELECT min(cost) FILTER (WHERE meets_min_lot) FROM batch_enum) > (SELECT min(cost) FROM batch_enum)
                                                                          AS the_minimum_lot_rule_binds;

-- ============================================================================
-- SECTION 8: A bicycle - frame and two wheels (BOM, dependent demand)
-- ============================================================================
-- Only bicycles have external demand (10 a period, 4 periods). Lead time 0:
-- the frame and wheels of a period's bicycles must be there that period. The
-- wheel shop makes at most 40 wheels a period: the wheels of 20 bicycles.

.print ''
.print '>>> SECTION 8: Bicycle BOM - frame + 2 wheels, wheel shop of 40 a period'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE bike_items AS SELECT * FROM (VALUES
 ('bicycle', 4.0, 100.0, 10.0), ('frame', 1.0, 60.0, 10.0), ('wheel', 0.5, 50.0, 10.0))
 t(item, holding_cost, setup_cost, lot_multiple);
CREATE OR REPLACE TABLE bike_bom AS SELECT * FROM (VALUES ('bicycle', 'frame', 1.0), ('bicycle', 'wheel', 2.0))
 t(parent_material_id, child_material_id, quantity_per);
CREATE OR REPLACE TABLE bike_demand AS SELECT 'bicycle' AS item, p AS period, 10.0 AS qty FROM range(1, 5) r(p);
CREATE OR REPLACE TABLE bike_usage AS SELECT * FROM (VALUES ('bicycle', 'assembly', 1.0), ('frame', 'frame_shop', 1.0),
 ('wheel', 'wheel_shop', 1.0)) t(item, resource, time_per_unit);
CREATE OR REPLACE TABLE bike_capacity AS
SELECT r AS resource, p AS period, CASE WHEN r = 'wheel_shop' THEN 40.0 ELSE 100.0 END AS available
FROM (VALUES ('assembly'), ('frame_shop'), ('wheel_shop')) s(r), range(1, 5) q(p);

-- The independent check: every bicycle plan in batches of 10, each with the
-- cheapest frame plan and wheel plan that supply it.
CREATE OR REPLACE TABLE bike_v4 AS SELECT a * 10.0 AS x1, b * 10.0 AS x2, c * 10.0 AS x3, d * 10.0 AS x4
FROM range(9) a(a), range(9) b(b), range(9) c(c), range(9) d(d);

CREATE OR REPLACE MACRO bike_cost(k, h, x1, x2, x3, x4, r1, r2, r3, r4) AS
k * ((x1 > 0)::INT + (x2 > 0)::INT + (x3 > 0)::INT + (x4 > 0)::INT)
  + h * ((x1 - r1) + (x1 + x2 - r1 - r2) + (x1 + x2 + x3 - r1 - r2 - r3) + (x1 + x2 + x3 + x4 - r1 - r2 - r3 - r4));

CREATE OR REPLACE MACRO bike_covers(x1, x2, x3, x4, r1, r2, r3, r4, cap) AS
x1 >= r1 AND x1 + x2 >= r1 + r2 AND x1 + x2 + x3 >= r1 + r2 + r3 AND x1 + x2 + x3 + x4 = r1 + r2 + r3 + r4
AND greatest(x1, x2, x3, x4) <= cap;

CREATE OR REPLACE TABLE bike_optimum AS
WITH b AS (SELECT *, bike_cost(100, 4, x1, x2, x3, x4, 10, 10, 10, 10) AS cost FROM bike_v4
           WHERE bike_covers(x1, x2, x3, x4, 10, 10, 10, 10, 100)),
child AS (SELECT b.x1, b.x2, b.x3, b.x4,
            min(bike_cost(60, 1, f.x1, f.x2, f.x3, f.x4, b.x1, b.x2, b.x3, b.x4))
              FILTER (WHERE bike_covers(f.x1, f.x2, f.x3, f.x4, b.x1, b.x2, b.x3, b.x4, 100)) AS frames,
            min(bike_cost(50, 0.5, f.x1, f.x2, f.x3, f.x4, 2 * b.x1, 2 * b.x2, 2 * b.x3, 2 * b.x4))
              FILTER (WHERE bike_covers(f.x1, f.x2, f.x3, f.x4, 2 * b.x1, 2 * b.x2, 2 * b.x3, 2 * b.x4, 40)) AS wheels
          FROM b, bike_v4 f GROUP BY ALL)
SELECT min(b.cost + frames + wheels) AS optimum FROM b JOIN child USING (x1, x2, x3, x4);

CREATE OR REPLACE TABLE bike_plan AS
SELECT * FROM opt_lotsize_by('bike_demand', 'bike_items', 'bike_usage', 'bike_capacity', bom_data := 'bike_bom',
                             algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

CREATE OR REPLACE TABLE bike_objectives AS
SELECT * FROM opt_lotsize_objectives_by('bike_demand', 'bike_items', 'bike_usage', 'bike_capacity',
                                        bom_data := 'bike_bom',
                                        algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

SELECT model_id, value AS total_cost FROM bike_objectives WHERE metric = 'total_cost' ORDER BY value DESC, model_id;

SELECT item, list(production ORDER BY period) AS production, list(dependent_demand ORDER BY period) AS drawn_by_parent,
       list(inventory ORDER BY period) AS inventory
FROM bike_plan WHERE model_id = 'exact' GROUP BY item ORDER BY item;

SELECT
    (SELECT optimum FROM bike_optimum) = 480.0                                         AS bike_enumerated_optimum_is_480,
    bool_and(value = (SELECT optimum FROM bike_optimum)) FILTER (WHERE model_id IN ('exact', 'best_of'))
                                                                                       AS exact_matches_enumerated_optimum,
    bool_and(value >= 1.2 * (SELECT optimum FROM bike_optimum)) FILTER (WHERE model_id = 'lot_for_lot')
                                                                                       AS lot_for_lot_at_least_20pct_worse,
    bool_and(value >= (SELECT optimum FROM bike_optimum))                              AS no_member_beats_the_optimum
FROM bike_objectives WHERE metric = 'total_cost';

SELECT
    bool_and(c.dependent_demand = m.quantity_per * b.production) AS child_draw_is_quantity_per_times_parent_lot
FROM bike_plan c JOIN bike_plan b ON b.model_id = c.model_id AND b.period = c.period AND b.item = 'bicycle'
JOIN bike_bom m ON m.parent_material_id = 'bicycle' AND m.child_material_id = c.item;

SELECT
    bool_and(inventory = before + production - demand - dependent_demand) AS bike_inventory_balance_with_dependent_demand,
    bool_and(inventory >= 0)                                              AS no_component_ever_short,
    bool_and(production % 10 = 0)                                         AS bike_lots_are_multiples_of_10
FROM (SELECT *, coalesce(lag(inventory) OVER (PARTITION BY model_id, item ORDER BY period), 0) AS before FROM bike_plan);

SELECT bool_and(load <= available) AS bike_capacity_per_resource_and_period
FROM (SELECT p.model_id, p.period, u.resource,
             list_sum(list(u.time_per_unit * p.production ORDER BY p.item)) AS load, any_value(c.available) AS available
      FROM bike_plan p JOIN bike_usage u USING (item) JOIN bike_capacity c ON c.resource = u.resource AND c.period = p.period
      GROUP BY ALL);

-- ============================================================================
-- SECTION 9: Two-stage scenarios (sample average approximation)
-- ============================================================================
-- Two items share a line of 60 a period for 4 periods, in batches of 10. Five
-- equally likely demand scenarios, the same totals, different timing. Production
-- and setups are fixed now; inventory and late delivery follow per scenario.
-- exact's plan is optimal FOR THIS SAMPLE of five scenarios, not for the demand
-- distribution they were drawn from.

.print ''
.print '>>> SECTION 9: Demand scenarios - optimal for the sample, not the distribution'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE saa_demand AS
SELECT item, period, scenario, qty FROM (VALUES
  ('A', 1, [20.0, 30.0, 10.0, 20.0]), ('A', 2, [40.0, 10.0, 10.0, 20.0]), ('A', 3, [10.0, 30.0, 30.0, 10.0]),
  ('A', 4, [20.0, 20.0, 0.0, 40.0]), ('A', 5, [10.0, 10.0, 50.0, 10.0]),
  ('B', 1, [30.0, 10.0, 20.0, 20.0]), ('B', 2, [10.0, 30.0, 20.0, 20.0]), ('B', 3, [20.0, 20.0, 30.0, 10.0]),
  ('B', 4, [30.0, 20.0, 10.0, 20.0]), ('B', 5, [10.0, 20.0, 20.0, 30.0])) v(item, scenario, d),
LATERAL (SELECT generate_subscripts(d, 1) AS period, unnest(d) AS qty);

CREATE OR REPLACE TABLE saa_items AS SELECT * FROM (VALUES ('A', 1.0, 50.0, 10.0, 5.0), ('B', 2.0, 50.0, 10.0, 4.0))
  t(item, holding_cost, setup_cost, lot_multiple, backlog_cost);
CREATE OR REPLACE TABLE saa_usage AS SELECT * FROM (VALUES ('A', 'line', 1.0), ('B', 'line', 1.0)) t(item, resource, time_per_unit);
CREATE OR REPLACE TABLE saa_capacity AS SELECT 'line' AS resource, range::INTEGER AS period, 60.0 AS available FROM range(1, 5);

-- Every first-stage plan: per item 7^4 = 2401 lot vectors; per scenario the
-- net position is held (positive) or late (negative) and must end >= 0; a
-- pair of item plans must fit the line every period. The cheapest pair is the
-- SAA optimum.
CREATE OR REPLACE TABLE saa_lists AS SELECT item, scenario, list(qty ORDER BY period) AS d FROM saa_demand GROUP BY ALL;

CREATE OR REPLACE TABLE saa_item_plans AS
WITH lot AS (SELECT range::DOUBLE AS q FROM range(0, 70, 10)),
plan AS (SELECT a.q AS x1, b.q AS x2, c.q AS x3, e.q AS x4 FROM lot a, lot b, lot c, lot e),
net AS (
  SELECT l.item, l.scenario, p.*,
         x1 - d[1] AS n1, x1 + x2 - d[1] - d[2] AS n2, x1 + x2 + x3 - d[1] - d[2] - d[3] AS n3,
         x1 + x2 + x3 + x4 - d[1] - d[2] - d[3] - d[4] AS n4
  FROM saa_lists l, plan p)
SELECT n.item, x1, x2, x3, x4,
       any_value(i.setup_cost) * ((x1 > 0)::INT + (x2 > 0)::INT + (x3 > 0)::INT + (x4 > 0)::INT)
       + avg(i.holding_cost * (greatest(n1, 0) + greatest(n2, 0) + greatest(n3, 0) + greatest(n4, 0))
             + i.backlog_cost * (greatest(-n1, 0) + greatest(-n2, 0) + greatest(-n3, 0) + greatest(-n4, 0))) AS cost
FROM net n JOIN saa_items i USING (item)
GROUP BY n.item, x1, x2, x3, x4
HAVING bool_and(n4 >= 0);

CREATE OR REPLACE TABLE saa_optimum AS
SELECT min(a.cost + b.cost) AS optimum
FROM saa_item_plans a JOIN saa_item_plans b
  ON a.item = 'A' AND b.item = 'B' AND a.x1 + b.x1 <= 60 AND a.x2 + b.x2 <= 60 AND a.x3 + b.x3 <= 60
 AND a.x4 + b.x4 <= 60;

CREATE OR REPLACE TABLE saa_plan AS
SELECT * FROM opt_lotsize_by('saa_demand', 'saa_items', 'saa_usage', 'saa_capacity', scenario_col := 'scenario',
                             algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

CREATE OR REPLACE TABLE saa_objectives AS
SELECT * FROM opt_lotsize_objectives_by('saa_demand', 'saa_items', 'saa_usage', 'saa_capacity', scenario_col := 'scenario',
                                        algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

SELECT model_id, value AS expected_cost_over_the_sample FROM saa_objectives WHERE metric = 'total_cost'
ORDER BY value DESC, model_id;

SELECT item, list(production ORDER BY period) AS first_stage_production
FROM (SELECT DISTINCT item, period, production FROM saa_plan WHERE model_id = 'exact') GROUP BY item ORDER BY item;

SELECT
    (SELECT optimum FROM saa_optimum) = 376.0                                       AS saa_enumerated_optimum_is_376,
    bool_and(value = (SELECT optimum FROM saa_optimum)) FILTER (WHERE model_id IN ('exact', 'best_of'))
                                                                                    AS exact_optimal_for_the_sample,
    bool_and(value >= 1.2 * (SELECT optimum FROM saa_optimum)) FILTER (WHERE model_id = 'lot_for_lot')
                                                                                    AS lot_for_lot_at_least_20pct_worse,
    bool_and(value >= (SELECT optimum FROM saa_optimum))                            AS no_member_beats_the_sample_optimum
FROM saa_objectives WHERE metric = 'total_cost';

-- Production and setups are first stage: one value per item and period, in
-- every scenario. Per scenario, inventory - backlog accumulates production -
-- demand, and every backlog is cleared by period 4.
SELECT bool_and(n_prod = 1 AND n_setup = 1 AND n = 5) AS production_shared_by_all_scenarios
FROM (SELECT model_id, item, period, count(DISTINCT production) AS n_prod, count(DISTINCT setup) AS n_setup,
             count(*) AS n FROM saa_plan GROUP BY ALL);

SELECT
    bool_and(inventory - backlog = net)                      AS saa_balance_per_scenario,
    bool_and(inventory >= 0 AND backlog >= 0)                AS saa_no_negative_stock_or_backlog,
    bool_and(backlog = 0) FILTER (WHERE period = 4)          AS saa_backlog_cleared_by_last_period
FROM (SELECT *, sum(production - demand) OVER (PARTITION BY model_id, item, scenario ORDER BY period) AS net
      FROM saa_plan);

SELECT bool_and(load <= 60.0) AS saa_line_within_capacity_every_period
FROM (SELECT model_id, period, list_sum(list(production ORDER BY item)) AS load
      FROM (SELECT DISTINCT model_id, item, period, production FROM saa_plan) GROUP BY ALL);

-- ============================================================================
-- SECTION 10: Comparing members - opt_lotsize_objectives_by
-- ============================================================================
-- summary rows: total_cost, setup_cost, holding_cost, backlog_cost, setups,
-- bound, gap, proven_optimal and utilization[<resource>,p<period>].

.print ''
.print '>>> SECTION 10: All members side by side on the bakery'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE bakery_objectives AS
SELECT * FROM opt_lotsize_objectives_by('bakery_demand', 'bakery_items', 'bakery_usage', 'bakery_capacity',
                                        algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

PIVOT (SELECT model_id, metric, value FROM bakery_objectives
       WHERE metric IN ('total_cost', 'setups', 'setup_cost', 'holding_cost', 'proven_optimal', 'utilization[oven,p3]'))
ON metric USING any_value(value) ORDER BY model_id;

SELECT
    max(value) FILTER (WHERE model_id = 'exact' AND metric = 'proven_optimal') = 1      AS objectives_exact_is_proven,
    max(value) FILTER (WHERE model_id = 'lot_for_lot' AND metric = 'proven_optimal') = 0 AS objectives_lot_for_lot_not_proven,
    max(value) FILTER (WHERE model_id = 'lot_for_lot' AND metric = 'setups')
      > max(value) FILTER (WHERE model_id = 'exact' AND metric = 'setups')               AS lot_for_lot_sets_up_more_often,
    max(value) FILTER (WHERE metric LIKE 'utilization[%') <= 1                           AS objectives_utilization_at_most_one,
    bool_and(abs(value - (SELECT r.total_cost FROM bakery_solved s WHERE s.member = model_id)) < 1e-9)
        FILTER (WHERE metric = 'total_cost')                                             AS objectives_match_scalar_calls
FROM bakery_objectives;

-- ============================================================================
-- SECTION 11: A holiday order nobody can bake in time
-- ============================================================================
-- 200 extra cakes on day 3: days 1-3 offer 340 oven minutes against 400 loaves
-- due. Without a backlog cost no plan exists: every member says infeasible and
-- names the oven on day 3. With one, the cakes come late, cleared by day 6.

.print ''
.print '>>> SECTION 11: Infeasible demand, then backlog'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE holiday_demand AS
SELECT item, period, qty + CASE WHEN item = 'cake' AND period = 3 THEN 200.0 ELSE 0.0 END AS qty FROM bakery_demand;

SELECT bool_and(status = 'infeasible' AND violated = 'capacity[oven,p3]' AND production IS NULL)
       AS holiday_infeasible_names_oven_day_3_every_member
FROM opt_lotsize_by('holiday_demand', 'bakery_items', 'bakery_usage', 'bakery_capacity',
                    algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

SELECT
    bool_and(status = 'optimal' AND guarantee = 'exact')     AS holiday_with_backlog_is_solved_exactly,
    bool_and(backlog = 0) FILTER (WHERE period = 6)          AS holiday_backlog_cleared_by_day_6,
    sum(backlog) FILTER (WHERE item = 'cake') > 0            AS holiday_cakes_delivered_late
FROM opt_lotsize_by('holiday_demand', 'bakery_items', 'bakery_usage', 'bakery_capacity', backlog_cost := 2.0,
                    algorithms := ['exact']);

.print ''
.print '============================================================================='
.print 'LOT SIZING EXAMPLES COMPLETE'
.print '============================================================================='
