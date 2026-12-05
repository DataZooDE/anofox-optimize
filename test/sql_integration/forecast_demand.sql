-- siblings: anofox_forecast FROM community
--
-- anofox-forecast's forecasts become opt_lotsize_by's demand: the point
-- forecast as one demand, and the interval (yhat_lower, yhat, yhat_upper) as
-- three equally likely demand scenarios through scenario_col.
--
-- The history is a 4-week season with no noise around last year's pattern
-- shifted by +1 per week, and the method is SeasonalNaive: the forecast is the
-- last season repeated, which this file checks independently. Levels are high
-- enough that yhat_lower stays positive: the interval is symmetric around yhat,
-- so the scenarios' mean demand IS the point forecast (checked below).
--
-- Every assertion row is (assertion, ok).

LOAD anofox_optimize;
LOAD anofox_forecast;

CREATE TABLE sales AS
SELECT item, DATE '2026-01-05' + INTERVAL (7 * i) DAY AS week,
       (base[i % 4 + 1] + i)::DOUBLE AS units
FROM (VALUES ('bread', [130, 110, 120, 140]), ('cake', [60, 90, 70, 80])) t(item, base), range(0, 12) r(i);

CREATE TABLE fc AS
SELECT * FROM ts_forecast_by('sales', item, week, units, 'SeasonalNaive', 4, '1w', MAP {'seasonal_period': '4'});

SELECT 'forecast: SeasonalNaive repeats the last season, 4 weeks per item' AS assertion,
       count(*) = 8 AND bool_and(f.yhat = s.units) AS ok
FROM fc f JOIN sales s ON s.item = f.item AND s.week = f.ds - INTERVAL 28 DAY;

SELECT 'forecast: the interval is symmetric and positive (so it can be demand)' AS assertion,
       bool_and(yhat_lower > 0 AND abs((yhat_lower + yhat_upper) / 2 - yhat) < 1e-9) AS ok
FROM fc;

-- One demand per item and week: the point forecast.
CREATE TABLE point_demand AS SELECT item, ds AS period, yhat AS qty FROM fc;
-- Three scenarios per item and week: the interval's ends and the point.
CREATE TABLE scen_demand AS
SELECT item, ds AS period, s.scenario, CASE s.scenario WHEN 'low' THEN yhat_lower WHEN 'mid' THEN yhat
                                                        ELSE yhat_upper END AS qty
FROM fc, (VALUES ('low'), ('mid'), ('high')) s(scenario);

CREATE TABLE bakery_items AS SELECT * FROM (VALUES ('bread', 1.0, 150.0), ('cake', 2.0, 120.0))
    t(item, holding_cost, setup_cost);
CREATE TABLE bakery_usage AS SELECT item, 'oven' AS resource, 1.0 AS time_per_unit FROM bakery_items;
CREATE TABLE bakery_capacity AS SELECT DISTINCT 'oven' AS resource, ds AS period, 400.0 AS available FROM fc;

CREATE TABLE point_plan AS
SELECT * FROM opt_lotsize_by('point_demand', 'bakery_items', 'bakery_usage', 'bakery_capacity',
    algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact']);
CREATE TABLE scen_plan AS
SELECT * FROM opt_lotsize_by('scen_demand', 'bakery_items', 'bakery_usage', 'bakery_capacity',
    scenario_col := 'scenario', algorithms := ['lot_for_lot', 'silver_meal_capacitated', 'exact']);
CREATE TABLE point_obj AS
SELECT * FROM opt_lotsize_objectives_by('point_demand', 'bakery_items', 'bakery_usage', 'bakery_capacity',
    algorithms := ['exact']);
CREATE TABLE scen_obj AS
SELECT * FROM opt_lotsize_objectives_by('scen_demand', 'bakery_items', 'bakery_usage', 'bakery_capacity',
    scenario_col := 'scenario', algorithms := ['exact']);

SELECT 'point: the plan''s demand is the forecast, row for row (TIMESTAMP periods from ds)' AS assertion,
       count(*) = 3 * 8 AND bool_and(p.demand = f.yhat) AND bool_and(p.status IN ('optimal', 'feasible')) AS ok
FROM point_plan p JOIN fc f ON f.item = p.item AND f.ds = p.period;

SELECT 'point: feasible and balanced (inventory = previous + production - demand >= 0)' AS assertion,
       bool_and(inventory >= 0 AND coalesce(backlog, 0) = 0 AND abs(inventory - (prev + production - demand)) < 1e-9) AS ok
FROM (SELECT *, coalesce(lag(inventory) OVER (PARTITION BY model_id, item ORDER BY period), 0) AS prev
      FROM point_plan);

SELECT 'scenarios: one row per model, item, week and scenario' AS assertion,
       count(*) = 3 * 2 * 4 * 3 AND bool_and(status IN ('optimal', 'feasible')) AS ok
FROM scen_plan;

SELECT 'scenarios: production and setups are shared by every scenario (first stage)' AS assertion,
       bool_and(np = 1 AND ns = 1) AS ok
FROM (SELECT count(DISTINCT production) AS np, count(DISTINCT setup) AS ns
      FROM scen_plan GROUP BY model_id, item, period);

-- No backlog_cost: every scenario is met on time, the high one included.
SELECT 'scenarios: cumulative production covers every scenario''s cumulative demand' AS assertion,
       bool_and(cum_prod >= cum_dem - 1e-9 AND inventory >= 0 AND coalesce(backlog, 0) = 0) AS ok
FROM (SELECT *, sum(production) OVER w AS cum_prod, sum(demand) OVER w AS cum_dem
      FROM scen_plan WINDOW w AS (PARTITION BY model_id, item, scenario ORDER BY period));

SELECT 'scenarios: each scenario''s inventory balances on the shared production' AS assertion,
       bool_and(abs(inventory - (prev + production - demand)) < 1e-9) AS ok
FROM (SELECT *, coalesce(lag(inventory) OVER (PARTITION BY model_id, item, scenario ORDER BY period), 0) AS prev
      FROM scen_plan);

-- Holding is linear in demand and the scenarios average to the point forecast, so the SAA
-- plan's expected cost is its cost on the point forecast; it covers more, so it can't be cheaper.
SELECT 'scenarios: hedging the interval costs at least the point plan (exact vs exact)' AS assertion,
       s.value >= p.value - 1e-6 AS ok
FROM scen_obj s, point_obj p WHERE s.metric = 'total_cost' AND p.metric = 'total_cost';

SELECT 'scenarios: the exact SAA plan''s cost is the mean over scenarios of setup + holding' AS assertion,
       abs(o.value - c.cost) < 1e-6 AS ok
FROM scen_obj o,
     (SELECT sum(CASE WHEN p.setup THEN i.setup_cost ELSE 0 END) / 3 + sum(i.holding_cost * p.inventory) / 3 AS cost
      FROM scen_plan p JOIN bakery_items i USING (item) WHERE p.model_id = 'exact') c
WHERE o.metric = 'total_cost';
