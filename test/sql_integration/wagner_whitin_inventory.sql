-- siblings: anofox_inventory FROM 'http://get.erpl.io'
--
-- anofox-inventory's inv_wagner_whitin (uncapacitated single-item lot sizing,
-- solved by its own dynamic program) against opt_lotsize on the same instance.
-- Both charge a fixed cost per order/setup and holding on end-of-period stock,
-- so with ample capacity the exact costs must agree, and with a tight capacity
-- Wagner-Whitin's cost is a lower bound. inv_lot_for_lot and
-- opt_lotsize_lot_for_lot are the same rule and must agree too.
--
-- The demand has a zero period and a lumpy tail, so ordering in every period
-- is clearly worse than the optimum, and a capacity of 70 binds (Wagner-Whitin
-- orders more than 70 at once).
--
-- Every assertion row is (assertion, ok).

LOAD anofox_optimize;
LOAD anofox_inventory;

CREATE TABLE inst AS
SELECT [20.0, 50.0, 10.0, 0.0, 40.0, 30.0, 60.0, 10.0] AS demand, 100.0 AS setup_cost, 1.0 AS holding_cost;

CREATE MACRO lot_items(k, h) AS
    [{'holding_cost': h, 'setup_cost': k, 'setup_time': NULL::DOUBLE, 'min_lot': NULL::DOUBLE,
      'max_lot': NULL::DOUBLE, 'lot_multiple': NULL::DOUBLE, 'initial_inventory': NULL::DOUBLE,
      'backlog_cost': NULL::DOUBLE}];

CREATE TABLE res AS
SELECT inv_wagner_whitin(demand, setup_cost, holding_cost) AS ww,
       inv_lot_for_lot(demand, setup_cost, holding_cost) AS l4l,
       opt_lotsize_exact([[demand]], lot_items(setup_cost, holding_cost), [[1.0]],
                         [[1e6 for x in demand]], []) AS ample,
       opt_lotsize_lot_for_lot([[demand]], lot_items(setup_cost, holding_cost), [[1.0]],
                               [[1e6 for x in demand]], []) AS ample_l4l,
       opt_lotsize_exact([[demand]], lot_items(setup_cost, holding_cost), [[1.0]],
                         [[70.0 for x in demand]], []) AS tight
FROM inst;

SELECT 'instance: the optimum is far from ordering every period' AS assertion,
       ww.total_cost < l4l.total_cost - 100 AS ok FROM res;

SELECT 'ample capacity: opt_lotsize_exact is optimal with an exact certificate' AS assertion,
       ample.status = 'optimal' AND ample.guarantee = 'exact' AS ok FROM res;

SELECT 'ample capacity: opt_lotsize_exact total_cost = inv_wagner_whitin total_cost (within 1e-6)' AS assertion,
       abs(ample.total_cost - ww.total_cost) <= 1e-6 AS ok FROM res;

SELECT 'ample capacity: the setup and holding parts agree too' AS assertion,
       abs(ample.setup_cost - ww.ordering_cost) <= 1e-6 AND abs(ample.holding_cost - ww.holding_cost) <= 1e-6
       AND list_sum([s::INT for s in flatten(ample.setup)]) = ww.num_orders AS ok FROM res;

SELECT 'ample capacity: opt lot_for_lot = inv_lot_for_lot (the zero-demand period skipped)' AS assertion,
       abs(ample_l4l.total_cost - l4l.total_cost) <= 1e-6 AND l4l.num_orders = 7 AS ok FROM res;

SELECT 'tight capacity: Wagner-Whitin is a lower bound on the capacitated exact cost' AS assertion,
       tight.status = 'optimal' AND ww.total_cost <= tight.total_cost + 1e-6 AS ok FROM res;

SELECT 'tight capacity: the capacity binds (strictly dearer) and the plan respects it' AS assertion,
       tight.total_cost > ww.total_cost + 1e-6
       AND list_max(tight.production[1]) <= 70.0
       AND list_max(ample.production[1]) > 70.0 AS ok FROM res;

-- The table form, fed the same instance as rows, gives the same exact cost.
CREATE TABLE ww_demand AS
SELECT 'sku' AS item, p AS period, (SELECT demand FROM inst)[p] AS qty FROM range(1, 9) r(p);
CREATE TABLE ww_items AS SELECT 'sku' AS item, holding_cost, setup_cost FROM inst;
CREATE TABLE ww_usage AS SELECT 'sku' AS item, 'line' AS resource, 1.0 AS time_per_unit;
CREATE TABLE ww_capacity AS SELECT 'line' AS resource, p AS period, 1e6 AS available FROM range(1, 9) r(p);

SELECT 'table form: opt_lotsize_objectives_by exact total_cost = inv_wagner_whitin' AS assertion,
       abs(o.value - r.ww.total_cost) <= 1e-6 AS ok
FROM opt_lotsize_objectives_by('ww_demand', 'ww_items', 'ww_usage', 'ww_capacity', algorithms := ['exact']) o, res r
WHERE o.metric = 'total_cost';
