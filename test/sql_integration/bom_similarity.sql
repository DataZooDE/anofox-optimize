-- siblings: anofox_similarity FROM community
--
-- anofox-similarity's BOM explosion feeds opt_lotsize_by's bom_data.
--
-- A bicycle needs a frame and two wheels; a wheel needs a rim and four spokes. A
-- scooter shares the wheel but is not planned here: the explosion of 'bicycle'
-- must leave it (and its deck) out. The BOM goes through similarity's own
-- canonical tables (items_to_bom_header / items_to_bom_component), so
-- quantity_per arrives as its DECIMAL(18,6), not a DOUBLE we typed ourselves.
--
-- Every assertion row is (assertion, ok); scripts/sibling_integration.py fails
-- on any ok that is not true.

LOAD anofox_optimize;
LOAD anofox_similarity;

CREATE TABLE bom_items AS SELECT * FROM (VALUES
    ('bicycle', 'frame', 1.0), ('bicycle', 'wheel', 2.0),
    ('wheel', 'rim', 1.0), ('wheel', 'spoke', 4.0),
    ('scooter', 'deck', 1.0), ('scooter', 'wheel', 2.0)) t(parent_id, child_id, quantity);
CREATE TABLE bom_header AS FROM items_to_bom_header('bom_items', 'INTEGRATION');
CREATE TABLE bom_component AS FROM items_to_bom_component('bom_items');
CREATE TABLE bike_bom AS FROM bom_explosion_multilevel('bicycle', 10, 'bom_header', 'bom_component');

-- The explosion is what we think it is: two levels, four edges, no scooter.
SELECT 'explosion: the 4 bicycle edges over 2 levels, no scooter or deck' AS assertion,
       list(e ORDER BY e) = ['bicycle>frame*1.0', 'bicycle>wheel*2.0', 'wheel>rim*1.0', 'wheel>spoke*4.0'] AS ok
FROM (SELECT parent_material_id || '>' || child_material_id || '*' || quantity_per::DOUBLE AS e FROM bike_bom);

-- Items: every material the explosion reaches.
CREATE TABLE bike_items AS SELECT * FROM (VALUES
    ('bicycle', 4.0, 100.0, 10.0), ('frame', 1.0, 60.0, 10.0), ('wheel', 0.5, 50.0, 10.0),
    ('rim', 0.2, 30.0, NULL), ('spoke', 0.01, 20.0, NULL)) t(item, holding_cost, setup_cost, lot_multiple);
SELECT 'items: exactly the materials of the explosion' AS assertion,
       (SELECT list(item ORDER BY item) FROM bike_items) =
       (SELECT list(DISTINCT m ORDER BY m) FROM (SELECT parent_material_id AS m FROM bike_bom
                                                UNION SELECT child_material_id FROM bike_bom)) AS ok;

-- External demand: bicycles every period, and 4 spare wheels in period 2.
CREATE TABLE bike_demand AS
SELECT 'bicycle' AS item, p AS period, 10.0 AS qty FROM range(1, 5) r(p)
UNION ALL SELECT 'wheel', 2, 4.0;
CREATE TABLE bike_usage AS SELECT * FROM (VALUES
    ('bicycle', 'assembly', 1.0), ('frame', 'frame_shop', 1.0), ('wheel', 'wheel_shop', 1.0),
    ('rim', 'wheel_shop', 0.5), ('spoke', 'spoke_shop', 1.0)) t(item, resource, time_per_unit);
CREATE TABLE bike_capacity AS
SELECT r AS resource, p AS period,
       CASE r WHEN 'wheel_shop' THEN 80.0 WHEN 'spoke_shop' THEN 200.0 ELSE 100.0 END AS available
FROM (VALUES ('assembly'), ('frame_shop'), ('wheel_shop'), ('spoke_shop')) s(r), range(1, 5) q(p);

-- bom_data straight from the explosion macro, as a '(SELECT ...)' string: no copy in between.
CREATE TABLE bike_plan AS
SELECT * FROM opt_lotsize_by('bike_demand', 'bike_items', 'bike_usage', 'bike_capacity',
    bom_data := '(FROM bom_explosion_multilevel(''bicycle'', 10, ''bom_header'', ''bom_component''))',
    algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);
CREATE TABLE bike_obj AS
SELECT * FROM opt_lotsize_objectives_by('bike_demand', 'bike_items', 'bike_usage', 'bike_capacity',
    bom_data := 'bike_bom', algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact', 'best_of']);

SELECT 'plan: every algorithm returns a plan (optimal or feasible), 5 items x 4 periods' AS assertion,
       count(*) = 4 * 20 AND bool_and(status IN ('optimal', 'feasible')) AND bool_and(production IS NOT NULL)
         AND count(DISTINCT model_id) = 4 AS ok
FROM bike_plan;

SELECT 'plan: exact is optimal with an exact certificate' AS assertion,
       bool_and(status = 'optimal' AND guarantee = 'exact') AS ok
FROM bike_plan WHERE model_id = 'exact';

-- Feasibility, checked here and not taken from the family.
SELECT 'feasible: no negative production, inventory or backlog; nothing left in backlog' AS assertion,
       bool_and(production >= 0 AND inventory >= 0 AND coalesce(backlog, 0) = 0) AS ok
FROM bike_plan;

SELECT 'feasible: lots are multiples of lot_multiple' AS assertion,
       bool_and(i.lot_multiple IS NULL OR p.production % i.lot_multiple = 0) AS ok
FROM bike_plan p JOIN bike_items i USING (item);

SELECT 'feasible: setup whenever something is made' AS assertion,
       bool_and(production = 0 OR setup) AS ok
FROM bike_plan;

-- Capacity: per resource and period, the load summed in item order in doubles, no tolerance.
SELECT 'feasible: every resource within capacity in every period' AS assertion,
       bool_and(load <= c.available) AS ok
FROM (SELECT p.model_id, u.resource, p.period,
             list_sum(list(u.time_per_unit * p.production ORDER BY p.item)) AS load
      FROM bike_plan p JOIN bike_usage u USING (item) GROUP BY ALL) l
JOIN bike_capacity c USING (resource, period);

-- The inventory balance the family claims to generate.
SELECT 'balance: inventory = previous + production - demand - dependent_demand' AS assertion,
       bool_and(abs(inventory - (prev + production - demand - dependent_demand)) < 1e-9) AS ok
FROM (SELECT *, coalesce(lag(inventory) OVER (PARTITION BY model_id, item ORDER BY period), 0) AS prev
      FROM bike_plan);

-- The point of the flow: dependent demand is parents' production x quantity_per, over both levels.
SELECT 'bom: dependent_demand = sum over parents of production x quantity_per (both levels)' AS assertion,
       bool_and(abs(c.dependent_demand - coalesce(d.need, 0)) < 1e-9) AS ok
FROM bike_plan c
LEFT JOIN (SELECT p.model_id, b.child_material_id AS item, p.period,
                  sum(p.production * b.quantity_per::DOUBLE) AS need
           FROM bike_plan p JOIN bike_bom b ON p.item = b.parent_material_id GROUP BY ALL) d
USING (model_id, item, period);

SELECT 'bom: the level-2 demand is drawn (spokes = 4 x wheels made, period by period)' AS assertion,
       bool_and(s.dependent_demand = 4 * w.production) AND sum(s.dependent_demand) > 0 AS ok
FROM bike_plan s JOIN bike_plan w ON w.model_id = s.model_id AND w.period = s.period AND w.item = 'wheel'
WHERE s.item = 'spoke';

-- Wheels come in tens, so 2 x 40 + 4 = 84 needed leaves stock at the end.
SELECT 'bom: wheels made = 2 x bicycles made + 4 spares + the wheels left at the end' AS assertion,
       bool_and(wheels = 2 * bikes + 4 + wheels_left) AS ok
FROM (SELECT model_id, sum(production) FILTER (WHERE item = 'wheel') AS wheels,
             sum(production) FILTER (WHERE item = 'bicycle') AS bikes,
             sum(inventory) FILTER (WHERE item = 'wheel' AND period = 4) AS wheels_left
      FROM bike_plan GROUP BY model_id);

SELECT 'objectives: the explosion as a table and as a string give the same exact cost' AS assertion,
       (SELECT value FROM bike_obj WHERE model_id = 'exact' AND metric = 'total_cost') =
       (SELECT value FROM opt_lotsize_objectives_by('bike_demand', 'bike_items', 'bike_usage', 'bike_capacity',
            bom_data := '(FROM bom_explosion_multilevel(''bicycle'', 10, ''bom_header'', ''bom_component''))',
            algorithms := ['exact']) WHERE metric = 'total_cost') AS ok;

SELECT 'objectives: exact is no dearer than either heuristic, best_of equals exact' AS assertion,
       max(value) FILTER (WHERE model_id = 'exact') <= min(value) FILTER (WHERE model_id IN ('lot_for_lot', 'silver_meal_capacitated'))
       AND max(value) FILTER (WHERE model_id = 'exact') = max(value) FILTER (WHERE model_id = 'best_of') AS ok
FROM bike_obj WHERE metric = 'total_cost';

SELECT 'objectives: the plan''s own cost (setup + end-of-period holding) is the reported total_cost' AS assertion,
       bool_and(abs(o.value - c.cost) < 1e-6) AS ok
FROM bike_obj o JOIN (SELECT p.model_id, sum(CASE WHEN p.setup THEN i.setup_cost ELSE 0 END
                                             + i.holding_cost * p.inventory) AS cost
                      FROM bike_plan p JOIN bike_items i USING (item) GROUP BY ALL) c USING (model_id)
WHERE o.metric = 'total_cost';
