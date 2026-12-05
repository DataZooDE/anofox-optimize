-- Fixed tables the ```sql examples in README.md, docs/ and the Claude Code skills run against
-- (scripts/check_doc_snippets.py). Deterministic literals only. A table grows here when an
-- example needs it; a fixture must never paper over a real documentation bug (an unknown
-- argument, a wrong column, a binder error).
--
-- The scheduling instance is pilot P6 from test/sql/pilot_scenarios.test: 10 jobs, asymmetric
-- setups, Held-Karp optimum 60 computed outside this extension, EDD 617.

-- cartons(carton_id, size): docs/guides/01-getting-started.md, the README's first example.
CREATE TABLE cartons AS
SELECT * FROM (VALUES (1, 448.0), (2, 460.0), (3, 450.0),
                      (4, 337.0), (5, 340.0), (6, 403.0)) AS t(carton_id, size);

-- shipments(shipment_id, weight, value): 550 + 450 fills the 1000 capacity exactly.
CREATE TABLE shipments AS
SELECT * FROM (VALUES (1, 550.0, 600.0), (2, 450.0, 520.0), (3, 300.0, 310.0),
                      (4, 250.0, 300.0), (5, 200.0, 190.0), (6, 120.0, 150.0)) AS t(shipment_id, weight, value);

-- candidates(item_id, value, weight)
CREATE TABLE candidates AS SELECT shipment_id AS item_id, value, weight FROM shipments;

-- items(item_id, warehouse_id, size): two warehouses.
CREATE TABLE items AS
SELECT i AS item_id, 1 + (i % 2) AS warehouse_id, 100.0 + ((i * 137) % 400) AS size
FROM range(1, 21) t(i);

-- ordered_items(pos, item_id, size)
CREATE TABLE ordered_items AS
SELECT row_number() OVER (ORDER BY item_id) AS pos, item_id, size FROM items;

-- p6: the pilot scheduling instance as arrays.
CREATE TABLE p6 AS SELECT
  [4.0,6.0,5.0,6.0,4.0,6.0,5.0,3.0,3.0,3.0]::DOUBLE[] AS proc,
  [26.0,41.0,38.0,22.0,12.0,61.0,28.0,18.0,45.0,24.0]::DOUBLE[] AS due,
  [2.0,8.0,1.0,5.0,8.0,2.0,8.0,2.0,2.0,1.0]::DOUBLE[] AS prio,
  [0.0,1.0,1.0,4.0,6.0,5.0,4.0,2.0,5.0,0.0,3.0,0.0,0.0,0.0,1.0,7.0,5.0,6.0,4.0,8.0,8.0,1.0,0.0,7.0,0.0,4.0,0.0,0.0,2.0,9.0,6.0,0.0,5.0,0.0,1.0,9.0,0.0,5.0,3.0,3.0,0.0,0.0,3.0,9.0,0.0,0.0,1.0,5.0,0.0,2.0,3.0,4.0,4.0,6.0,5.0,0.0,0.0,8.0,6.0,6.0,0.0,6.0,9.0,0.0,6.0,9.0,0.0,7.0,2.0,0.0,8.0,0.0,0.0,5.0,5.0,8.0,7.0,0.0,3.0,0.0,6.0,8.0,1.0,6.0,0.0,6.0,8.0,5.0,0.0,2.0,0.0,4.0,8.0,0.0,8.0,7.0,0.0,2.0,6.0,0.0,4.0,7.0,3.0,1.0,2.0,4.0,4.0,7.0,0.0,4.0,0.0,1.0,7.0,7.0,4.0,3.0,7.0,7.0,5.0,6.0,0.0]::DOUBLE[] AS setup,
  10::BIGINT AS n;

-- jobs(job, minutes, due, priority): P6 as rows, job ids 1..10.
CREATE TABLE jobs AS
SELECT j AS job, p6.proc[j] AS minutes, p6.due[j] AS due, p6.prio[j] AS priority
FROM p6, range(1, 11) t(j);

-- schedule_setups(from_job, to_job, cost): P6's (n+1)^2 matrix as triples, 0 = virtual start.
CREATE TABLE schedule_setups AS
SELECT i AS from_job, j AS to_job, p6.setup[i * 11 + j + 1] AS cost
FROM p6, range(0, 11) a(i), range(1, 11) b(j)
WHERE i <> j;

-- setup_costs(from_job, to_job, cost): job-to-job changeovers, ids 1..10, no virtual start.
CREATE TABLE setup_costs AS SELECT * FROM schedule_setups WHERE from_job > 0;

-- changeovers(from_id, to_id, value): the pairs table schedule_by takes; from_id NULL = first job.
CREATE TABLE changeovers AS
SELECT CASE WHEN from_job = 0 THEN NULL ELSE from_job END AS from_id, to_job AS to_id, cost AS value
FROM schedule_setups;

-- jobs_input / fixture: the scheduling arrays under the names the guides use (p, d, w, s, n).
-- fixture also carries a knapsack instance (v, w, cap) on which greedy-by-ratio is not optimal:
-- weights are P6's priorities, so w serves both.
CREATE TABLE jobs_input AS SELECT proc AS p, due AS d, prio AS w, setup AS s, n FROM p6;
CREATE TABLE fixture AS
SELECT proc AS p, due AS d, prio AS w, setup AS s, n,
       [5.0,15.0,1.0,9.0,14.0,3.0,13.0,4.0,3.0,1.0]::DOUBLE[] AS v, 20.0 AS cap
FROM p6;

-- inputs: one row with every family's arrays, under the names docs/guides/04 uses.
CREATE TABLE inputs AS
SELECT p, d, w, s, n,
       [0.10, 0.08, 0.12, 0.07, 0.09, 0.11]::DOUBLE[] AS mu,
       [0.040,0.006,0.010,0.002,0.004,0.008,
        0.006,0.030,0.004,0.003,0.005,0.002,
        0.010,0.004,0.060,0.006,0.007,0.012,
        0.002,0.003,0.006,0.020,0.002,0.003,
        0.004,0.005,0.007,0.002,0.035,0.006,
        0.008,0.002,0.012,0.003,0.006,0.050]::DOUBLE[] AS cov,
       (SELECT list(size ORDER BY item_id) FROM items) AS sizes,
       1000.0 AS cap
FROM jobs_input;

-- setup_costs_pairs(from_id, to_id, value): setup_costs as the pairs table sequence_by takes.
CREATE TABLE setup_costs_pairs AS
SELECT from_job AS from_id, to_job AS to_id, cost AS value FROM setup_costs;

-- orders(order_id, lines, priority): pick-wave orders.
CREATE TABLE orders AS
SELECT * FROM (VALUES (101, 12.0, 5.0), (102, 30.0, 1.0), (103, 8.0, 3.0), (104, 25.0, 2.0),
                      (105, 5.0, 4.0), (106, 18.0, 5.0), (107, 22.0, 1.0), (108, 9.0, 2.0))
       AS t(order_id, lines, priority);

-- products(sku, margin, demand) and substitution(from_id, to_id, value): a shelf where
-- a high-margin, low-demand product is worth a slot only as a recapture sink.
CREATE TABLE products AS
SELECT * FROM (VALUES ('A', 5.0, 100.0), ('B', 3.0, 120.0), ('C', 8.0, 20.0),
                      ('D', 4.0, 90.0), ('E', 2.0, 150.0), ('F', 6.0, 40.0))
       AS t(sku, margin, demand);
CREATE TABLE substitution AS
SELECT * FROM (VALUES ('A', 'C', 0.6), ('B', 'C', 0.5), ('D', 'C', 0.4), ('E', 'F', 0.5),
                      ('A', 'B', 0.2), ('B', 'A', 0.2), ('D', 'A', 0.3), ('E', 'B', 0.3))
       AS t(from_id, to_id, value);

-- assets(ticker, expected_return) and covariance(from_id, to_id, value), each pair once.
CREATE TABLE assets AS
SELECT * FROM (VALUES ('AAA', 0.10), ('BBB', 0.08), ('CCC', 0.12), ('DDD', 0.07), ('EEE', 0.09))
       AS t(ticker, expected_return);
CREATE TABLE covariance AS
SELECT * FROM (VALUES ('AAA', 'AAA', 0.040), ('BBB', 'BBB', 0.030), ('CCC', 'CCC', 0.060),
                      ('DDD', 'DDD', 0.020), ('EEE', 'EEE', 0.035),
                      ('AAA', 'BBB', 0.006), ('AAA', 'CCC', 0.030), ('BBB', 'CCC', 0.004),
                      ('CCC', 'EEE', 0.007), ('DDD', 'EEE', 0.002))
       AS t(from_id, to_id, value);

-- family:mckp
-- mckp: 6 warehouses x 3 levers (none, automation, extra staffing), budgets 90 cash and 6 heads;
-- the optimum is 220 (all 729 plans enumerated in test/sql/usecase_mckp.test).
CREATE TABLE levers AS
SELECT u AS warehouse, ['none', 'automation', 'staffing'][o + 1] AS lever,
       [0, 20 + (u * 13) % 17, 2 + (u * 5) % 4][o + 1]::DOUBLE AS cash,
       [0, 0, 1 + (u * 3) % 3][o + 1]::DOUBLE AS heads,
       [0, 30 + (u * 11) % 23, 18 + (u * 7) % 19][o + 1]::DOUBLE AS saving
FROM range(0, 6) a(u), range(0, 3) b(o);
-- mckp: 15 regions x 4 spend levels with an S-shaped response, one budget; optimum 264 at 100.
CREATE TABLE spend_levels AS
SELECT r AS region, l AS level, (l * (5 + (r * 3) % 6))::DOUBLE AS spend,
       ((2 + (r * 7) % 9) * [0, 1, 4, 5][l + 1])::DOUBLE AS lift
FROM range(1, 16) a(r), range(0, 4) b(l);
-- /family:mckp

-- family:lotsize
-- lot_demand(item, period, qty), lot_items(item, holding_cost, setup_cost, setup_time, lot_multiple),
-- lot_usage(item, resource, time_per_unit), lot_capacity(resource, period, available): a bakery, 3 items x 6 days,
-- one oven that runs only 60 minutes on day 3 (test/sql/usecase_lotsize.test proves the optimum, 693).
CREATE TABLE lot_demand AS
SELECT * FROM (VALUES
 ('bread', 1, 30.0), ('bread', 2, 20.0), ('bread', 3, 40.0), ('bread', 4, 20.0), ('bread', 5, 30.0), ('bread', 6, 20.0),
 ('cake',  1, 10.0), ('cake',  2, 10.0), ('cake',  3, 20.0), ('cake',  4, 10.0), ('cake',  5, 10.0), ('cake',  6, 10.0),
 ('rolls', 1, 20.0), ('rolls', 2, 20.0), ('rolls', 3, 30.0), ('rolls', 4, 10.0), ('rolls', 5, 20.0), ('rolls', 6, 20.0))
       AS t(item, period, qty);
CREATE TABLE lot_items AS
SELECT * FROM (VALUES ('bread', 0.5, 60.0, 20.0, 10.0), ('cake', 1.0, 80.0, 25.0, 10.0), ('rolls', 0.4, 50.0, 15.0, 10.0))
       AS t(item, holding_cost, setup_cost, setup_time, lot_multiple);
CREATE TABLE lot_usage AS SELECT item, 'oven' AS resource, 1.0 AS time_per_unit FROM lot_items;
CREATE TABLE lot_capacity AS
SELECT 'oven' AS resource, p AS period, CASE WHEN p = 3 THEN 60.0 ELSE 140.0 END AS available FROM range(1, 7) r(p);
-- /family:lotsize

-- family:transport
-- brake_plants(source, qty), brake_customers(sink, qty, priority) and
-- brake_freight(source, sink, unit_cost): 588 brake sets against 735 ordered.
CREATE TABLE brake_plants AS
SELECT source, qty::DOUBLE AS qty FROM (VALUES ('Brno', 151), ('Lyon', 208), ('Porto', 229)) AS t(source, qty);
CREATE TABLE brake_customers AS
SELECT sink, qty::DOUBLE AS qty, priority::DOUBLE AS priority
FROM (VALUES ('Axle-OEM', 125, 2), ('Bolt-Moto', 113, 1), ('Crank-Auto', 158, 3),
             ('Disc-Truck', 114, 5), ('Ebike-Co', 100, 1), ('Fleet-Bus', 125, 4)) AS t(sink, qty, priority);
CREATE TABLE brake_freight AS
SELECT p.source, c.sink, f.cost::DOUBLE AS unit_cost
FROM (VALUES (1, 1, 11), (1, 2, 14), (1, 3, 21), (1, 4, 21), (1, 5, 32), (1, 6, 35),
             (2, 1, 13), (2, 2, 10), (2, 3,  4), (2, 4,  5), (2, 5, 15), (2, 6, 19),
             (3, 1, 30), (3, 2, 27), (3, 3, 20), (3, 4, 19), (3, 5,  9), (3, 6,  5)) AS f(i, j, cost)
JOIN (SELECT source, row_number() OVER (ORDER BY source) AS i FROM brake_plants) p USING (i)
JOIN (SELECT sink, row_number() OVER (ORDER BY sink) AS j FROM brake_customers) c USING (j);
-- /family:transport

-- family:multidim
-- vm_demand(vm, resource, amount): one row per VM and resource; host_size(dim, capacity): one row per
-- resource. Six VMs that fill two hosts exactly (VMs 1, 3, 5 and 2, 4, 6), listed by role.
CREATE TABLE vm_demand AS
SELECT vm, unnest(['cpu', 'ram']) AS resource, unnest([cpu, ram]) AS amount
FROM (VALUES (1, 14.0, 16.0), (2, 15.0, 20.0), (3, 4.0, 72.0), (4, 5.0, 68.0), (5, 14.0, 40.0), (6, 12.0, 40.0))
     AS t(vm, cpu, ram);
CREATE TABLE host_size AS SELECT * FROM (VALUES ('cpu', 32.0), ('ram', 128.0)) AS t(dim, capacity);

-- consignment_dims(item, dim, value, amount): one row per consignment and dimension, the value repeated;
-- truck(dim, capacity). Heavy-and-small against light-and-bulky consignments.
CREATE TABLE consignment_dims AS
SELECT item, unnest(['kg', 'm3']) AS dim, value, unnest([kg, m3]) AS amount
FROM (VALUES (1, 264.0, 270.0, 1.0), (2, 375.0, 340.0, 3.0), (3, 513.0, 260.0, 9.0), (4, 738.0, 90.0, 12.0),
             (5, 570.0, 360.0, 9.0), (6, 407.0, 330.0, 5.0), (7, 564.0, 100.0, 9.0), (8, 488.0, 50.0, 11.0),
             (9, 240.0, 250.0, 2.0), (10, 532.0, 410.0, 3.0), (11, 479.0, 300.0, 8.0), (12, 439.0, 360.0, 9.0),
             (13, 578.0, 50.0, 10.0), (14, 469.0, 60.0, 10.0))
     AS t(item, value, kg, m3);
CREATE TABLE truck AS SELECT * FROM (VALUES ('kg', 1000.0), ('m3', 20.0)) AS t(dim, capacity);
-- /family:multidim
