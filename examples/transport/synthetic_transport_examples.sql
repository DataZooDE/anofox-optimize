-- ============================================================================
-- Allocation (Transport) Examples - Synthetic Data
-- ============================================================================
-- Business case: force majeure. A fire at a supplier cuts front-brake output:
-- three plants can make 588 brake sets this week against 735 ordered by six
-- OEM customers (80%). Each plant is close to two customers and far from the
-- rest. Who gets what, from which plant - at least freight, by priority,
-- fairly, or with every customer served from one plant only?
--
-- Every optimum below is proven in plain SQL, never by trusting the solver
-- members: min_cost by MODI potentials (reduced costs >= 0), fair_share by
-- construction (588 / 735 with every lane present), max_priority_fill by the
-- priority-order exchange argument, single_source by enumerating all 3^6
-- plant-per-customer assignments. A query whose row is made only of booleans
-- is a check: every column must be true.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/transport/synthetic_transport_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'ALLOCATION EXAMPLES - brake sets under force majeure (80% supply)'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The data - 3 plants, 6 customers, 18 lanes
-- ============================================================================

.print ''
.print '>>> SECTION 1: Plants, customers and freight per brake set'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE plants AS SELECT * FROM (VALUES
  ('Brno', 1, 151.0), ('Lyon', 2, 208.0), ('Porto', 3, 229.0)) t(plant, i, supply);

CREATE OR REPLACE TABLE customers AS SELECT * FROM (VALUES
  ('Axle-OEM',   1, 125.0, 2.0), ('Bolt-Moto',  2, 113.0, 1.0), ('Crank-Auto', 3, 158.0, 3.0),
  ('Disc-Truck', 4, 114.0, 5.0), ('Ebike-Co',   5, 100.0, 1.0), ('Fleet-Bus',  6, 125.0, 4.0))
  t(customer, j, demand, priority);

CREATE OR REPLACE TABLE freight AS SELECT i::BIGINT AS i, j::BIGINT AS j, cost::DOUBLE AS cost FROM (VALUES
  (1, 1, 11), (1, 2, 14), (1, 3, 21), (1, 4, 21), (1, 5, 32), (1, 6, 35),
  (2, 1, 13), (2, 2, 10), (2, 3,  4), (2, 4,  5), (2, 5, 15), (2, 6, 19),
  (3, 1, 30), (3, 2, 27), (3, 3, 20), (3, 4, 19), (3, 5,  9), (3, 6,  5)) t(i, j, cost);

SELECT sum(supply) AS supply FROM plants;
SELECT sum(demand) AS demand FROM customers;

-- The scalar form takes arrays: supply and demand by position, one entry per
-- lane in lane_source / lane_sink / lane_cost (1-based positions).
CREATE OR REPLACE TABLE inst AS SELECT
  (SELECT list(supply ORDER BY i) FROM plants) AS s,
  (SELECT list(demand ORDER BY j) FROM customers) AS d,
  (SELECT list(priority ORDER BY j) FROM customers) AS pr,
  (SELECT list(i ORDER BY i, j) FROM freight) AS ls,
  (SELECT list(j ORDER BY i, j) FROM freight) AS lk,
  (SELECT list(cost ORDER BY i, j) FROM freight) AS lc;

-- ============================================================================
-- SECTION 2: min_cost - every member
-- ============================================================================
-- Every objective first ships as much as the lanes allow, then at least cost.
-- proportional (pro-rata) and priority_fill are the deliberately weak baselines.

.print ''
.print '>>> SECTION 2: Scalar member calls under min_cost'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE min_cost_solved AS
SELECT m AS member,
       CASE m WHEN 'proportional'  THEN opt_transport_proportional(s, d, pr, ls, lk, lc, 'min_cost', false)
              WHEN 'priority_fill' THEN opt_transport_priority_fill(s, d, pr, ls, lk, lc, 'min_cost', false)
              WHEN 'lp'            THEN opt_transport_lp(s, d, pr, ls, lk, lc, 'min_cost', false)
              WHEN 'mip'           THEN opt_transport_mip(s, d, pr, ls, lk, lc, 'min_cost', false)
              ELSE                      opt_transport_best_of(s, d, pr, ls, lk, lc, 'min_cost', false) END AS r
FROM inst, (VALUES ('proportional'), ('priority_fill'), ('lp'), ('mip'), ('best_of')) t(m);

SELECT member, list_sum(r.flow) AS shipped, round(r.total_cost, 2) AS freight, round(r.min_fill, 3) AS worst_fill,
       r.status, r.guarantee, r.bound, r.gap, r.shadow_price
FROM min_cost_solved ORDER BY r.total_cost, member;

.print ''
.print 'Feasibility: per plant, lanes summed in lane order (list_sum) <= supply; per customer, received + unmet = demand'

SELECT
    bool_and(list_sum([r.flow[k] FOR k IN range(1, 19) IF ls[k] = i]) <= s[i])          AS every_plant_within_supply,
    bool_and(list_sum([r.flow[k] FOR k IN range(1, 19) IF lk[k] = i]) <= d[i]) FILTER (WHERE i <= 6)
                                                                                         AS every_customer_within_demand,
    bool_and(abs(d[i] - list_sum([r.flow[k] FOR k IN range(1, 19) IF lk[k] = i]) - r.unmet[i]) < 1e-9)
        FILTER (WHERE i <= 6)                                                            AS received_plus_unmet_is_demand,
    bool_and(list_min(r.flow) >= 0)                                                      AS no_negative_flow,
    bool_and(r.violated IS NULL)                                                         AS unmet_demand_is_allowed_never_violated
FROM min_cost_solved, inst, range(1, 7) t(i);

-- ============================================================================
-- SECTION 3: The min_cost optimum, certified by MODI potentials
-- ============================================================================
-- Balance the shortage with a dummy plant 4 whose lanes carry the unmet demand
-- at a penalty of 1000 a unit. Solve u_i + v_j = c_ij on the lanes with flow
-- (a spanning tree: 3 + 1 + 6 - 1 = 9 cells), then every reduced cost
-- c_ij - u_i - v_j must be >= 0. That proves the plan optimal without trusting
-- the LP. The dummy's potential also prices one more brake set per plant.

.print ''
.print '>>> SECTION 3: MODI certificate of the min_cost plan'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE MACRO modi(ls, lk, lc, fl, um) AS TABLE
WITH RECURSIVE cells AS (
  SELECT unnest(ls) AS i, unnest(lk) AS j, unnest(lc) AS c, unnest(fl) AS x
  UNION ALL SELECT 4, j, 1000.0::DOUBLE, um[j] FROM range(1, 7) t(j)),
basic AS (SELECT * FROM cells WHERE x > 1e-9),
pot(kind, id, val) AS (
  SELECT 's', 1::BIGINT, 0.0::DOUBLE
  UNION
  SELECT CASE WHEN p.kind = 's' THEN 'k' ELSE 's' END,
         CASE WHEN p.kind = 's' THEN b.j ELSE b.i END,
         b.c - p.val
  FROM pot p JOIN basic b ON (p.kind = 's' AND b.i = p.id) OR (p.kind = 'k' AND b.j = p.id)),
u AS (SELECT id AS i, val AS u FROM pot WHERE kind = 's'),
v AS (SELECT id AS j, val AS v FROM pot WHERE kind = 'k')
SELECT (SELECT count(*) FROM basic) AS n_basic,
       (SELECT count(*) FROM u) AS n_u, (SELECT count(*) FROM v) AS n_v,
       (SELECT min(c - u - v) FROM cells JOIN u USING (i) JOIN v USING (j)) AS min_reduced,
       (SELECT list(u - (SELECT u FROM u WHERE i = 4) + 1000.0::DOUBLE ORDER BY i) FROM u WHERE i <= 3) AS price;

CREATE OR REPLACE TABLE modi_lp AS
SELECT m.* FROM min_cost_solved, inst, modi(inst.ls, inst.lk, inst.lc, min_cost_solved.r.flow, min_cost_solved.r.unmet) m
WHERE member = 'lp';

SELECT n_basic, n_u, n_v, min_reduced, price AS modi_price_per_plant FROM modi_lp;

SELECT
    n_basic = 9 AND n_u = 4 AND n_v = 6                                               AS basis_is_a_spanning_tree,
    min_reduced >= -1e-9                                                              AS every_reduced_cost_nonnegative,
    (SELECT r.total_cost FROM min_cost_solved WHERE member = 'lp') = 4222.0           AS certified_min_cost_is_4222,
    (SELECT list_sum(r.flow) FROM min_cost_solved WHERE member = 'lp') = 588.0        AS all_588_sets_ship
FROM modi_lp;

.print ''
.print 'Spread: solver members at the certified optimum; pro-rata >= 10% dearer'

SELECT
    bool_and(r.total_cost = 4222.0) FILTER (WHERE member IN ('lp', 'mip', 'best_of'))  AS lp_mip_best_of_match_modi_optimum,
    bool_and(r.total_cost >= 4222.0 - 1e-9)                                             AS no_member_beats_the_optimum,
    bool_and(r.total_cost >= 1.1 * 4222.0) FILTER (WHERE member = 'proportional')       AS proportional_at_least_10pct_dearer,
    bool_and(r.total_cost > 4222.0 AND r.min_fill < 0.8) FILTER (WHERE member = 'priority_fill')
                                                                                        AS priority_fill_dearer_and_starves_someone
FROM min_cost_solved;

-- ============================================================================
-- SECTION 4: Reading the certificate (guarantee, bound, gap)
-- ============================================================================
-- A solver member reports 'exact' with gap 0 when every stage was proven
-- optimal; under min_cost its bound is on total_cost, a LOWER bound. The
-- baselines report 'heuristic' with the bound of the same LP lp solves: here
-- the MODI-certified optimum 4222, so their gap is how far their freight is
-- from it.

.print ''
.print '>>> SECTION 4: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT
    bool_and(r.gap = 0 AND r.bound = r.total_cost AND r.status = 'optimal')
        FILTER (WHERE r.guarantee = 'exact')                                            AS exact_means_gap_zero_and_cost_equals_bound,
    bool_and(r.guarantee = 'exact') FILTER (WHERE member IN ('lp', 'mip', 'best_of'))  AS solver_members_claim_exact,
    bool_and(r.guarantee = 'heuristic' AND r.bound = 4222.0
             AND abs(r.gap - (r.total_cost - 4222.0) / r.total_cost) < 1e-12 AND r.gap > 0)
        FILTER (WHERE member IN ('proportional', 'priority_fill'))                      AS baselines_bound_is_the_proven_optimum,
    bool_and(r.total_cost >= (SELECT r.bound FROM min_cost_solved WHERE member = 'lp'))
                                                                                        AS exact_bound_is_a_valid_lower_bound
FROM min_cost_solved;

-- ============================================================================
-- SECTION 5: The shadow price - what one more brake set costs per plant
-- ============================================================================
-- shadow_price[i] = the change in total_cost for one more unit of supply at
-- plant i, everything re-optimised. Under a shortage the extra set IS shipped,
-- so the price is its cheapest freight. It must equal the MODI price, and a
-- re-solve with +1 supply must move the bill by exactly that much.

.print ''
.print '>>> SECTION 5: Shadow price = change in freight for +1 supply at a plant'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE plus_one AS
SELECT t.i, p.plant, opt_transport_lp([s[x] + CASE WHEN x = t.i THEN 1.0 ELSE 0.0 END FOR x IN range(1, 4)],
                                      d, pr, ls, lk, lc, 'min_cost', false).total_cost AS cost_plus_one
FROM inst, range(1, 4) t(i) JOIN plants p ON p.i = t.i;

SELECT pl.plant, (SELECT r.shadow_price[pl.i] FROM min_cost_solved WHERE member = 'lp') AS shadow_price,
       pl.cost_plus_one - 4222.0 AS freight_change_on_resolve
FROM plus_one pl ORDER BY pl.i;

SELECT
    (SELECT r.shadow_price FROM min_cost_solved WHERE member = 'lp') = [14.0, 5.0, 19.0]    AS shadow_prices_are_14_5_19,
    (SELECT bool_and(abs(r.shadow_price[i] - (SELECT price FROM modi_lp)[i]) < 1e-6)
     FROM min_cost_solved, range(1, 4) t(i) WHERE member = 'lp')                             AS shadow_price_equals_modi_price,
    (SELECT bool_and(abs(pl.cost_plus_one - 4222.0 - ms.r.shadow_price[pl.i]) < 1e-6)
     FROM plus_one pl, min_cost_solved ms WHERE ms.member = 'lp')                            AS shadow_price_equals_delta_cost_for_plus_one,
    (SELECT bool_and(r.shadow_price IS NULL) FROM min_cost_solved
     WHERE member IN ('proportional', 'priority_fill'))                                      AS baselines_have_no_shadow_price;

-- ============================================================================
-- SECTION 6: fair_share - everyone at the same fill rate, at least cost
-- ============================================================================
-- With every lane present the best lowest fill rate is total supply / total
-- demand = 588 / 735 = 0.8, by construction. Pro-rata is fair too, but blind to
-- freight; fair_share picks the cheapest fair plan.

.print ''
.print '>>> SECTION 6: fair_share - min fill = supply / demand'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE fair_solved AS
SELECT m AS member,
       CASE m WHEN 'proportional'  THEN opt_transport_proportional(s, d, pr, ls, lk, lc, 'fair_share', false)
              WHEN 'priority_fill' THEN opt_transport_priority_fill(s, d, pr, ls, lk, lc, 'fair_share', false)
              WHEN 'lp'            THEN opt_transport_lp(s, d, pr, ls, lk, lc, 'fair_share', false)
              WHEN 'mip'           THEN opt_transport_mip(s, d, pr, ls, lk, lc, 'fair_share', false)
              ELSE                      opt_transport_best_of(s, d, pr, ls, lk, lc, 'fair_share', false) END AS r
FROM inst, (VALUES ('proportional'), ('priority_fill'), ('lp'), ('mip'), ('best_of')) t(m);

SELECT member, round(r.min_fill, 4) AS min_fill, [round(f, 3) FOR f IN r.fill_rate] AS fill_by_customer,
       round(r.total_cost, 2) AS freight, r.guarantee, round(r.bound, 4) AS bound_on_min_fill
FROM fair_solved ORDER BY member;

SELECT
    (SELECT abs(r.min_fill - 588.0 / 735.0) < 1e-9 FROM fair_solved WHERE member = 'lp')     AS lp_min_fill_is_supply_over_demand,
    (SELECT list_max(r.fill_rate) - list_min(r.fill_rate) < 1e-9 FROM fair_solved WHERE member = 'lp')
                                                                                               AS lp_every_customer_same_fill,
    (SELECT r.guarantee = 'exact' AND abs(r.bound - r.min_fill) < 1e-9 FROM fair_solved WHERE member = 'lp')
                                                                                               AS fair_bound_is_on_min_fill,
    (SELECT r.min_fill < 0.5 FROM fair_solved WHERE member = 'priority_fill')                AS priority_fill_far_from_fair,
    (SELECT r.total_cost FROM fair_solved WHERE member = 'lp')
      < (SELECT r.total_cost FROM fair_solved WHERE member = 'proportional')                 AS cheapest_fair_plan_beats_pro_rata,
    (SELECT r.total_cost FROM fair_solved WHERE member = 'lp') >= 4222.0                      AS fairness_never_cheaper_than_min_cost,
    (SELECT bool_and(r.min_fill <= 588.0 / 735.0 + 1e-9) FROM fair_solved)                    AS no_member_beats_the_fair_optimum,
    (SELECT bool_and(list_sum([r.flow[k] FOR k IN range(1, 19) IF ls[k] = i]) <= s[i])
     FROM fair_solved, inst, range(1, 4) t(i))                                                AS fair_plans_within_supply;

-- mip ships WHOLE brake sets, a real restriction: 80% of 113 is 90.4. Its
-- fair optimum is the largest t with sum_j ceil(t * demand_j) <= 588 (every
-- customer gets at least t of its order, in whole units). The candidates are
-- every k / demand_j; the best one is found below without the extension.
CREATE OR REPLACE TABLE integer_fair_optimum AS
SELECT max(t) AS t FROM (
    SELECT k / c.demand AS t FROM customers c, range(0, 159) r(k) WHERE k <= c.demand)
WHERE (SELECT sum(ceil(t * demand - 1e-9)) FROM customers) <= 588;

SELECT t AS integer_fair_min_fill FROM integer_fair_optimum;

SELECT
    (SELECT abs(r.min_fill - t) < 1e-12 AND r.guarantee = 'exact' FROM fair_solved, integer_fair_optimum
     WHERE member = 'mip')                                                                    AS mip_matches_integer_fair_optimum,
    (SELECT bool_and(f = floor(f)) FROM fair_solved, unnest(r.flow) u(f) WHERE member = 'mip') AS mip_flows_are_whole_units,
    (SELECT t < 0.8 FROM integer_fair_optimum)                                                AS whole_units_cost_some_fairness;

-- ============================================================================
-- SECTION 7: max_priority_fill - priority-weighted delivery
-- ============================================================================
-- priority is the value of one delivered unit at that customer. On a complete
-- lane set the most priority-weighted delivery serves customers in descending
-- priority (an exchange argument), computed below in SQL.

.print ''
.print '>>> SECTION 7: max_priority_fill - serve the highest priority first'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE priority_optimum AS
WITH ord AS (SELECT j, demand, priority,
                    coalesce(sum(demand) OVER (ORDER BY priority DESC, j
                                               ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING), 0) AS before
             FROM customers)
SELECT sum(priority * greatest(0, least(demand, 588.0 - before))) AS v FROM ord;

CREATE OR REPLACE TABLE priority_solved AS
SELECT m AS member,
       CASE m WHEN 'proportional'  THEN opt_transport_proportional(s, d, pr, ls, lk, lc, 'max_priority_fill', false)
              WHEN 'priority_fill' THEN opt_transport_priority_fill(s, d, pr, ls, lk, lc, 'max_priority_fill', false)
              WHEN 'lp'            THEN opt_transport_lp(s, d, pr, ls, lk, lc, 'max_priority_fill', false)
              WHEN 'mip'           THEN opt_transport_mip(s, d, pr, ls, lk, lc, 'max_priority_fill', false)
              ELSE                      opt_transport_best_of(s, d, pr, ls, lk, lc, 'max_priority_fill', false) END AS r
FROM inst, (VALUES ('proportional'), ('priority_fill'), ('lp'), ('mip'), ('best_of')) t(m);

SELECT member, list_sum([pr[j] * (d[j] - r.unmet[j]) FOR j IN range(1, 7)]) AS priority_value,
       r.unmet AS unmet_by_customer, round(r.total_cost, 2) AS freight, r.guarantee, r.bound
FROM priority_solved, inst ORDER BY priority_value DESC, member;

SELECT
    bool_and(abs(list_sum([pr[j] * (d[j] - r.unmet[j]) FOR j IN range(1, 7)]) - v) < 1e-6)
        FILTER (WHERE member IN ('lp', 'mip', 'best_of'))                                AS solver_members_match_priority_optimum,
    bool_and(r.guarantee = 'exact' AND abs(r.bound - v) < 1e-6)
        FILTER (WHERE member = 'lp')                                                     AS priority_bound_is_on_weighted_units,
    bool_and(list_sum([pr[j] * (d[j] - r.unmet[j]) FOR j IN range(1, 7)]) <= v + 1e-6)  AS no_member_beats_priority_optimum,
    bool_and(list_sum([pr[j] * (d[j] - r.unmet[j]) FOR j IN range(1, 7)]) < 0.95 * v)
        FILTER (WHERE member = 'proportional')                                           AS pro_rata_at_least_5pct_less_priority_value
FROM priority_solved, inst, priority_optimum;

-- ============================================================================
-- SECTION 8: single_source - every customer from one plant
-- ============================================================================
-- A whole-lane choice an LP cannot make: lp refuses, mip and best_of solve it.
-- All 3^6 = 729 assignments enumerated: for a fixed assignment a plant
-- delivers min(supply, assigned demand), cheapest customers first; the optimum
-- delivers most, then cheapest.

.print ''
.print '>>> SECTION 8: single_source - 729 assignments enumerated'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE single_source_best AS
WITH a AS (SELECT row_number() OVER () AS aid, [a1, a2, a3, a4, a5, a6] AS asg
           FROM range(1, 4) t1(a1), range(1, 4) t2(a2), range(1, 4) t3(a3),
                range(1, 4) t4(a4), range(1, 4) t5(a5), range(1, 4) t6(a6)),
     c AS (SELECT a.aid, j.j, a.asg[j.j] AS i FROM a, range(1, 7) j(j)),
     x AS (SELECT c.aid, c.i, c.j, cu.demand, f.cost, p.supply,
                  coalesce(sum(cu.demand) OVER (PARTITION BY c.aid, c.i ORDER BY f.cost, c.j
                                                ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING), 0) AS before
           FROM c JOIN customers cu ON cu.j = c.j JOIN freight f ON f.i = c.i AND f.j = c.j JOIN plants p ON p.i = c.i),
     q AS (SELECT aid, greatest(0, least(demand, supply - before)) AS q, cost FROM x)
SELECT count(DISTINCT aid) OVER () AS assignments, sum(q) AS delivered, sum(q * cost) AS cost
FROM q GROUP BY aid ORDER BY delivered DESC, cost LIMIT 1;

CREATE OR REPLACE TABLE single_solved AS
SELECT m AS member,
       CASE m WHEN 'proportional'  THEN opt_transport_proportional(s, d, pr, ls, lk, lc, 'min_cost', true)
              WHEN 'priority_fill' THEN opt_transport_priority_fill(s, d, pr, ls, lk, lc, 'min_cost', true)
              WHEN 'lp'            THEN opt_transport_lp(s, d, pr, ls, lk, lc, 'min_cost', true)
              WHEN 'mip'           THEN opt_transport_mip(s, d, pr, ls, lk, lc, 'min_cost', true)
              ELSE                      opt_transport_best_of(s, d, pr, ls, lk, lc, 'min_cost', true) END AS r
FROM inst, (VALUES ('proportional'), ('priority_fill'), ('lp'), ('mip'), ('best_of')) t(m);

SELECT assignments, delivered AS enumerated_delivered, cost AS enumerated_cost FROM single_source_best;

SELECT member, list_sum(r.flow) AS shipped, r.total_cost AS freight, r.guarantee, r.status
FROM single_solved ORDER BY member;

SELECT
    (SELECT assignments = 729 AND delivered = 588.0 AND cost = 5722.0 FROM single_source_best)
                                                                                         AS enumerated_single_source_optimum_is_5722,
    bool_and(abs(r.total_cost - (SELECT cost FROM single_source_best)) < 1e-6 AND r.guarantee = 'exact')
        FILTER (WHERE member IN ('mip', 'best_of'))                                      AS mip_and_best_of_match_enumeration,
    bool_and(r.guarantee = 'refused' AND starts_with(r.status, 'refused') AND r.flow IS NULL AND r.total_cost IS NULL)
        FILTER (WHERE member = 'lp')                                                     AS lp_refuses_single_source,
    bool_and(len([k FOR k IN range(1, 19) IF lk[k] = j AND r.flow[k] > 0]) <= 1)
        FILTER (WHERE r.flow IS NOT NULL)                                                AS every_customer_from_at_most_one_plant,
    (SELECT bool_and(list_sum([x.r.flow[k] FOR k IN range(1, 19) IF ls[k] = i]) <= s[i])
     FROM single_solved x, inst, range(1, 4) t(i) WHERE x.r.flow IS NOT NULL)              AS single_source_plans_within_supply,
    (SELECT cost FROM single_source_best) - 4222.0 = 1500.0                              AS single_sourcing_costs_1500_more
FROM single_solved, inst, range(1, 7) t(j);

-- ============================================================================
-- SECTION 9: From tables - opt_transport_by (the flow schema)
-- ============================================================================
-- supply_data(source, qty), demand_data(sink, qty, priority),
-- lanes_data(source, sink, unit_cost); ids of any type. One row per lane per
-- algorithm. objective defaults to 'min_cost', algorithms to ['best_of'].

.print ''
.print '>>> SECTION 9: Long form with opt_transport_by'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE plant_supply AS SELECT plant AS source, supply AS qty FROM plants;
CREATE OR REPLACE TABLE customer_orders AS SELECT customer AS sink, demand AS qty, priority FROM customers;
CREATE OR REPLACE TABLE lanes AS
SELECT p.plant AS source, c.customer AS sink, f.cost AS unit_cost
FROM freight f JOIN plants p USING (i) JOIN customers c USING (j);

CREATE OR REPLACE TABLE flow_long AS
SELECT * FROM opt_transport_by('plant_supply', 'customer_orders', 'lanes',
                               algorithms := ['proportional', 'priority_fill', 'lp', 'mip', 'best_of']);

SELECT model_id, sum(flow) AS shipped, round(sum(cost), 2) AS freight, round(min(fill_rate), 3) AS worst_fill
FROM flow_long GROUP BY model_id ORDER BY freight, model_id;

SELECT source, list(sink || ': ' || flow ORDER BY sink) FILTER (WHERE flow > 0) AS shipments
FROM flow_long WHERE model_id = 'best_of' GROUP BY source ORDER BY source;

SELECT
    bool_and(shipped <= supply) AS long_form_every_plant_within_supply
FROM (SELECT model_id, source, list_sum(list(flow ORDER BY sink)) AS shipped, any_value(supply) AS supply
      FROM flow_long GROUP BY ALL);

SELECT
    bool_and(abs(received + unmet - demand) < 1e-9) AS long_form_received_plus_unmet_is_demand
FROM (SELECT model_id, sink, list_sum(list(flow ORDER BY source)) AS received, any_value(unmet) AS unmet,
             any_value(demand) AS demand
      FROM flow_long GROUP BY model_id, sink);

SELECT
    bool_and(freight = 4222.0) FILTER (WHERE model_id IN ('lp', 'mip', 'best_of')) AS long_form_solver_members_at_4222,
    bool_and(round(freight, 2) = 9807.09) FILTER (WHERE model_id = 'proportional') AS long_form_pro_rata_costs_9807_09
FROM (SELECT model_id, list_sum(list(cost ORDER BY row_order)) AS freight FROM flow_long GROUP BY model_id);

-- ============================================================================
-- SECTION 10: Comparing members - opt_transport_objectives_by
-- ============================================================================
-- Metrics: bound, delivered, gap, min_fill, priority_value, proven_optimal,
-- total_cost, unmet.

.print ''
.print '>>> SECTION 10: All members side by side, under each objective'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE objectives_all AS
SELECT 'min_cost' AS objective, * FROM opt_transport_objectives_by('plant_supply', 'customer_orders', 'lanes',
    algorithms := ['proportional', 'priority_fill', 'lp', 'mip', 'best_of'])
UNION ALL
SELECT 'fair_share', * FROM opt_transport_objectives_by('plant_supply', 'customer_orders', 'lanes',
    objective := 'fair_share', algorithms := ['proportional', 'priority_fill', 'lp', 'mip', 'best_of'])
UNION ALL
SELECT 'max_priority_fill', * FROM opt_transport_objectives_by('plant_supply', 'customer_orders', 'lanes',
    objective := 'max_priority_fill', algorithms := ['proportional', 'priority_fill', 'lp', 'mip', 'best_of'])
UNION ALL
SELECT 'single_source', * FROM opt_transport_objectives_by('plant_supply', 'customer_orders', 'lanes',
    single_source := true, algorithms := ['proportional', 'priority_fill', 'lp', 'mip', 'best_of']);

PIVOT (SELECT objective, model_id, metric, round(value, 3) AS value FROM objectives_all
       WHERE metric IN ('total_cost', 'min_fill', 'priority_value', 'proven_optimal'))
ON metric USING any_value(value) ORDER BY objective, model_id;

SELECT
    bool_and(value = 4222.0) FILTER (WHERE objective = 'min_cost' AND metric = 'total_cost'
                                     AND model_id IN ('lp', 'mip', 'best_of'))         AS objectives_min_cost_optimum,
    bool_and(abs(value - 0.8) < 1e-9) FILTER (WHERE objective = 'fair_share' AND metric = 'min_fill'
                                              AND model_id IN ('lp', 'best_of'))        AS objectives_fair_min_fill_0_8,
    bool_and(value = (SELECT v FROM priority_optimum))
        FILTER (WHERE objective = 'max_priority_fill' AND metric = 'priority_value'
                AND model_id IN ('lp', 'mip', 'best_of'))                               AS objectives_priority_optimum,
    bool_and(value = 5722.0) FILTER (WHERE objective = 'single_source' AND metric = 'total_cost'
                                     AND model_id IN ('mip', 'best_of'))                AS objectives_single_source_optimum,
    bool_and(value IS NULL) FILTER (WHERE objective = 'single_source' AND metric = 'total_cost'
                                    AND model_id = 'lp')                                 AS objectives_lp_refused_single_source,
    bool_and(value = 0) FILTER (WHERE metric = 'proven_optimal'
                                AND model_id IN ('proportional', 'priority_fill'))       AS objectives_baselines_never_proven
FROM objectives_all;

.print ''
.print '============================================================================='
.print 'ALLOCATION EXAMPLES COMPLETE'
.print '============================================================================='
