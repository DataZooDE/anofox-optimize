-- ============================================================================
-- Packing Examples - Synthetic Data
-- ============================================================================
-- Business case: a distribution centre loads cartons onto pallets (one size
-- dimension, pallet capacity 1000) at two docks, and places virtual machines
-- onto hosts (two dimensions: vCPU and RAM).
--
-- Both instances are built so the optimum is KNOWN without calling the
-- extension: every pallet (and every host) of a hidden plan is filled exactly,
-- so the L1 lower bound ceil(total / capacity) is met by a real packing.
-- The cartons are Falkenauer-style triplets: every carton is strictly between
-- a quarter and half a pallet, the case on which the greedy members stall
-- above the optimum.
--
-- Every query whose result row is made only of booleans is a CHECK: the
-- example fails if any of its columns is false.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/packing/synthetic_packing_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'PACKING EXAMPLES - opt_pack_* and opt_pack_vector_*'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The instance and its independently proven optimum
-- ============================================================================

.print ''
.print '>>> SECTION 1: Two docks of triplet cartons, optimum known by construction'
.print '-----------------------------------------------------------------------------'

-- Hidden plan: dock N fills 20 pallets, dock S fills 12, each with exactly
-- three cartons summing to 1000. Deterministic, no random().
CREATE OR REPLACE TABLE planned AS
WITH n AS (SELECT 'N' AS dock, p, 400 + (p * 37) % 91 AS a FROM range(0, 20) t(p)),
     s AS (SELECT 'S' AS dock, p, 380 + (p * 53) % 97 AS a FROM range(0, 12) t(p)),
     both_docks AS (SELECT dock, p, a, (1000 - a) // 2 + (p * 7) % 5 AS x FROM n
                    UNION ALL SELECT dock, p, a, (1000 - a) // 2 + (p * 3) % 7 AS x FROM s)
SELECT dock, p AS pallet, unnest([a, x, 1000 - a - x])::DOUBLE AS size FROM both_docks;

-- The cartons as the warehouse sees them: shuffled, numbered per dock.
CREATE OR REPLACE TABLE dock_cartons AS
SELECT dock, row_number() OVER (PARTITION BY dock ORDER BY hash(pallet * 1000 + size), pallet, size) AS carton, size
FROM planned;

.print 'Cartons per dock:'
SELECT dock, count(*) AS cartons, min(size) AS smallest, max(size) AS largest, sum(size) AS total
FROM dock_cartons GROUP BY dock ORDER BY dock;

-- The optimum, proven in SQL: the L1 bound says at least total / 1000 pallets,
-- the hidden plan packs exactly that many with every pallet full (summed in
-- carton order with list_sum, the fit rule). So optimum = L1 bound.
CREATE OR REPLACE TABLE dock_optimum AS
SELECT dock, ceil(list_sum(list(size ORDER BY carton)) / 1000.0) AS l1_bound,
       (SELECT count(DISTINCT pallet) FROM planned p WHERE p.dock = c.dock) AS planned_pallets
FROM dock_cartons c GROUP BY dock;

SELECT bool_and(l1_bound = planned_pallets) AS hidden_plan_meets_l1_bound,
       (SELECT bool_and(load = 1000.0) FROM (SELECT dock, pallet, list_sum(list(size ORDER BY size)) AS load
                                              FROM planned GROUP BY ALL)) AS every_planned_pallet_exactly_full,
       (SELECT bool_and(size > 250 AND size < 500) FROM dock_cartons) AS every_carton_between_quarter_and_half,
       (SELECT count(*) = 96 FROM dock_cartons) AS ninety_six_cartons
FROM dock_optimum;

.print 'Optimum per dock (L1 bound, met by the hidden plan):'
SELECT dock, l1_bound AS optimum_pallets FROM dock_optimum ORDER BY dock;

-- ============================================================================
-- SECTION 2: Every scalar member on dock N
-- ============================================================================
-- Same signature for every member: (items DOUBLE[], capacity DOUBLE).

.print ''
.print '>>> SECTION 2: Scalar members on dock N (optimum 20)'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE dock_n AS
SELECT list(size ORDER BY carton) AS sizes FROM dock_cartons WHERE dock = 'N';

CREATE OR REPLACE TABLE dock_n_results AS
SELECT unnest(['next_fit', 'first_fit_decreasing', 'best_fit_decreasing', 'worst_fit_decreasing',
               'local_search', 'bin_completion', 'best_of']) AS member,
       unnest([opt_pack_next_fit(sizes, 1000.0), opt_pack_first_fit_decreasing(sizes, 1000.0),
               opt_pack_best_fit_decreasing(sizes, 1000.0), opt_pack_worst_fit_decreasing(sizes, 1000.0),
               opt_pack_local_search(sizes, 1000.0), opt_pack_bin_completion(sizes, 1000.0),
               opt_pack_best_of(sizes, 1000.0)]) AS r,
       sizes
FROM dock_n;

SELECT member, r.bins_used AS pallets, r.guarantee, r.bound, round(r.gap, 4) AS gap
FROM dock_n_results ORDER BY r.bins_used, member;

-- The spread: next_fit (the deliberately weak member) is worst, the greedy
-- decreasing members stall at 24, bin_completion and best_of reach 20.
SELECT (SELECT r.bins_used FROM dock_n_results WHERE member = 'next_fit')
         > (SELECT r.bins_used FROM dock_n_results WHERE member = 'first_fit_decreasing') AS next_fit_worse_than_ffd,
       (SELECT r.bins_used FROM dock_n_results WHERE member = 'first_fit_decreasing') >= 22 AS ffd_two_or_more_pallets_over_optimum,
       (SELECT r.bins_used FROM dock_n_results WHERE member = 'bin_completion') = 20 AS bin_completion_reaches_optimum,
       (SELECT r.bins_used FROM dock_n_results WHERE member = 'best_of') = 20 AS best_of_reaches_optimum,
       (SELECT r.bins_used FROM dock_n_results WHERE member = 'best_of')
         = (SELECT min(r.bins_used) FROM dock_n_results) AS best_of_never_loses;

-- Feasibility of every member, by the fit rule: one bin per carton, bins
-- numbered 1..bins_used with none empty, and every bin's sizes summed in
-- CARTON order with list_sum in doubles within the capacity, no tolerance.
SELECT bool_and(len(r.assignment) = len(sizes)) AS one_assignment_per_carton,
       bool_and(list_min(r.assignment) >= 1 AND list_max(r.assignment) = r.bins_used
                AND len(list_distinct(r.assignment)) = r.bins_used) AS bins_contiguous_from_one,
       bool_and(r.bins_used >= ceil(list_sum(sizes) / 1000.0)) AS never_below_l1_bound
FROM dock_n_results;

SELECT max(load) <= 1000.0 AS every_pallet_within_capacity
FROM (SELECT member, r.assignment[i] AS bin, list_sum(list(sizes[i] ORDER BY i)) AS load
      FROM dock_n_results, generate_series(1, 60) g(i) GROUP BY ALL);

-- Aliases are true aliases: the canonical name returns the same struct.
SELECT opt_pack_bin_completion(sizes, 1000.0) = anofox_optimize_pack_bin_completion(sizes, 1000.0) AS alias_matches_canonical
FROM dock_n;

-- The fit rule is in item order, in doubles: 0.1 + 0.2 + 0.3 is
-- 0.6000000000000001, over a capacity of 0.6, so the three cannot share a bin.
SELECT opt_pack_first_fit_decreasing([0.1, 0.2, 0.3], 0.6).bins_used = 2 AS decimal_items_need_two_bins,
       list_sum([0.1, 0.2, 0.3]::DOUBLE[]) > 0.6 AS item_order_sum_exceeds_capacity;

-- ============================================================================
-- SECTION 3: The long form on a table, both docks at once (opt_pack_by)
-- ============================================================================

.print ''
.print '>>> SECTION 3: opt_pack_by - one row per carton, every member, both docks'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE loading_plan AS
FROM opt_pack_by('dock_cartons', 'carton', 'size', 1000.0, group_col := 'dock',
                 algorithms := ['next_fit', 'first_fit_decreasing', 'best_fit_decreasing', 'worst_fit_decreasing',
                                'local_search', 'bin_completion', 'best_of']);

.print 'First pallets of the best_of plan on dock S:'
SELECT bin AS pallet, list(item ORDER BY item) AS cartons, list_sum(list(size ORDER BY item)) AS load
FROM loading_plan WHERE dock = 'S' AND model_id = 'best_of' GROUP BY bin ORDER BY bin LIMIT 5;

-- Feasibility from the long form, for every member and dock.
SELECT (SELECT count(*) = 0 FROM (SELECT dock, model_id, item FROM loading_plan GROUP BY ALL HAVING count(*) <> 1))
           AS each_carton_on_exactly_one_pallet,
       (SELECT count(*) = 7 * 96 FROM loading_plan) AS every_member_placed_every_carton,
       (SELECT count(*) = 0 FROM (SELECT dock, model_id, bin, list_sum(list(size ORDER BY item)) AS load,
                                         any_value(capacity) AS cap
                                  FROM loading_plan GROUP BY ALL) WHERE load > cap) AS no_pallet_over_capacity,
       (SELECT bool_and(pallets >= l1_bound) FROM (SELECT dock, model_id, count(DISTINCT bin) AS pallets
                                                   FROM loading_plan GROUP BY ALL) JOIN dock_optimum USING (dock))
           AS no_member_below_l1_bound;

-- ============================================================================
-- SECTION 4: Comparing members with opt_pack_objectives_by
-- ============================================================================

.print ''
.print '>>> SECTION 4: opt_pack_objectives_by - the spread, per dock'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE pack_scores AS
PIVOT (FROM opt_pack_objectives_by('dock_cartons', 'carton', 'size', 1000.0, group_col := 'dock',
           algorithms := ['next_fit', 'first_fit_decreasing', 'best_fit_decreasing', 'worst_fit_decreasing',
                          'local_search', 'bin_completion', 'best_of']))
ON metric USING any_value(value) GROUP BY dock, model_id;

SELECT dock, model_id, bins_used, bound, round(gap, 4) AS gap, proven_optimal
FROM pack_scores ORDER BY dock, bins_used, model_id;

-- The summary agrees with the independent optimum, on both docks.
SELECT bool_and(bound = l1_bound) AS bound_is_sql_l1_bound,
       bool_and(bins_used >= optimum) AS nobody_beats_the_optimum,
       bool_and(bins_used = optimum) FILTER (WHERE model_id IN ('bin_completion', 'best_of')) AS bin_completion_and_best_of_optimal,
       bool_and(bins_used > optimum) FILTER (WHERE model_id IN ('next_fit', 'first_fit_decreasing',
                                             'best_fit_decreasing', 'worst_fit_decreasing')) AS greedy_members_stall_above
FROM pack_scores JOIN (SELECT dock, l1_bound, l1_bound AS optimum FROM dock_optimum) USING (dock);

SELECT bool_and(n.bins_used > b.bins_used) AS next_fit_measurably_worse_on_both_docks,
       bool_and((n.bins_used - b.bins_used) / b.bins_used >= 0.2) AS next_fit_at_least_20pct_more_pallets
FROM pack_scores n JOIN pack_scores b ON n.dock = b.dock AND n.model_id = 'next_fit' AND b.model_id = 'best_of';

-- ============================================================================
-- SECTION 5: Reading the certificate (guarantee, bound, gap)
-- ============================================================================
-- bound is the L1 lower bound; 'exact' means bins_used met it (gap 0);
-- 'heuristic' means it did not, with gap = (bins_used - bound) / bins_used,
-- which OVERSTATES the distance when the L1 bound is weak.

.print ''
.print '>>> SECTION 5: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT bool_and((proven_optimal = 1.0) = (bins_used = bound)) AS exact_iff_bins_meet_bound,
       bool_and(gap = 0) FILTER (WHERE proven_optimal = 1.0) AS exact_has_gap_zero,
       bool_and(abs(gap - (bins_used - bound) / bins_used) < 1e-12) AS gap_formula_holds,
       bool_and(bins_used >= bound) AS bound_is_a_lower_bound
FROM pack_scores;

SELECT DISTINCT guarantee = 'heuristic' AS long_form_carries_heuristic_label
FROM loading_plan WHERE model_id = 'next_fit';

-- ============================================================================
-- SECTION 6: Vector packing - VMs onto hosts (vCPU and RAM)
-- ============================================================================
-- 30 VMs, hosts of 32 vCPU / 128 GB. Ten hidden triples each fill a host
-- exactly in BOTH dimensions, and both totals need 10 hosts: optimum 10.
-- The VMs arrive grouped by role, the order next_fit is worst on.

.print ''
.print '>>> SECTION 6: opt_pack_vector_* - VM placement (optimum 10 hosts)'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE vms AS SELECT * FROM (VALUES
(1, 14, 16, 1), (2, 15, 20, 2), (3, 16, 24, 3), (4, 17, 16, 4), (5, 14, 20, 5),
(6, 15, 24, 6), (7, 16, 16, 7), (8, 17, 20, 8), (9, 14, 24, 9), (10, 15, 16, 10),
(11, 4, 72, 1), (12, 5, 68, 2), (13, 6, 64, 3), (14, 4, 60, 4), (15, 5, 56, 5),
(16, 6, 72, 6), (17, 4, 68, 7), (18, 5, 64, 8), (19, 6, 60, 9), (20, 4, 56, 10),
(21, 14, 40, 1), (22, 12, 40, 2), (23, 10, 40, 3), (24, 11, 52, 4), (25, 13, 52, 5),
(26, 11, 32, 6), (27, 12, 44, 7), (28, 10, 44, 8), (29, 12, 44, 9), (30, 13, 56, 10)
) t(vm, cpu, ram, planned_host);

CREATE OR REPLACE TABLE host_size AS SELECT * FROM (VALUES ('cpu', 32.0), ('ram', 128.0)) t(dim, capacity);

CREATE OR REPLACE TABLE vm_demand AS
SELECT vm, 'cpu' AS resource, cpu::DOUBLE AS amount FROM vms UNION ALL SELECT vm, 'ram', ram::DOUBLE FROM vms;

-- Independent proof of the optimum: every planned host full in both
-- dimensions (item-order list_sum), and the per-dimension L1 bound is 10.
SELECT count(*) = 10 AS ten_planned_hosts,
       bool_and(c = 32 AND r = 128) AS every_planned_host_exactly_full,
       (SELECT greatest(ceil(sum(cpu) / 32), ceil(sum(ram) / 128)) = 10 FROM vms) AS l1_bound_is_ten
FROM (SELECT planned_host, list_sum(list(cpu::DOUBLE ORDER BY vm)) AS c, list_sum(list(ram::DOUBLE ORDER BY vm)) AS r
      FROM vms GROUP BY planned_host);

CREATE OR REPLACE TABLE vm_lists AS
SELECT list([cpu, ram]::DOUBLE[] ORDER BY vm) AS sizes, [32.0, 128.0] AS cap FROM vms;

.print 'Scalar members (sizes DOUBLE[][], capacity DOUBLE[]):'
SELECT m AS member, r.bins_used AS hosts, r.guarantee, r.bound, round(r.gap, 4) AS gap FROM (
    SELECT 'next_fit' AS m, opt_pack_vector_next_fit(sizes, cap) AS r FROM vm_lists
    UNION ALL SELECT 'first_fit_decreasing', opt_pack_vector_first_fit_decreasing(sizes, cap) FROM vm_lists
    UNION ALL SELECT 'exact', opt_pack_vector_exact(sizes, cap) FROM vm_lists
    UNION ALL SELECT 'best_of', opt_pack_vector_best_of(sizes, cap) FROM vm_lists)
ORDER BY hosts, member;

CREATE OR REPLACE TABLE placed AS
FROM opt_pack_vector_by('vm_demand', 'vm', 'resource', 'amount', 'host_size',
                        algorithms := ['next_fit', 'first_fit_decreasing', 'exact', 'best_of']);

-- Feasibility of every member, from the long form: one host per VM (and one
-- row per VM and dimension), hosts 1..bins_used, and no host over capacity
-- in ANY dimension when summed in VM order with list_sum.
SELECT (SELECT count(*) = 0 FROM (SELECT model_id, item FROM placed GROUP BY ALL
                                  HAVING count(DISTINCT bin) <> 1 OR count(*) <> 2)) AS each_vm_on_one_host,
       (SELECT count(*) = 0 FROM (SELECT model_id, bin, dim, any_value(capacity) AS cap,
                                         list_sum(list(size ORDER BY item)) AS load
                                  FROM placed GROUP BY ALL) WHERE load > cap) AS no_host_over_capacity_in_any_dimension,
       (SELECT bool_and(max_bin = n_bins AND n_bins >= 10)
        FROM (SELECT model_id, max(bin) AS max_bin, count(DISTINCT bin) AS n_bins FROM placed GROUP BY model_id))
           AS hosts_contiguous_and_never_below_l1;

CREATE OR REPLACE TABLE vm_scores AS
PIVOT (FROM opt_pack_vector_objectives_by('vm_demand', 'vm', 'resource', 'amount', 'host_size',
           algorithms := ['next_fit', 'first_fit_decreasing', 'exact', 'best_of']))
ON metric USING any_value(value) GROUP BY model_id;

SELECT model_id, bins_used AS hosts, bound, round(gap, 4) AS gap, proven_optimal FROM vm_scores ORDER BY bins_used, model_id;

SELECT (SELECT bins_used FROM vm_scores WHERE model_id = 'exact') = 10 AS exact_matches_constructed_optimum,
       (SELECT bins_used FROM vm_scores WHERE model_id = 'best_of') = 10 AS best_of_matches_constructed_optimum,
       (SELECT bins_used FROM vm_scores WHERE model_id = 'next_fit') >= 12 AS next_fit_needs_at_least_12_hosts,
       (SELECT bins_used FROM vm_scores WHERE model_id = 'first_fit_decreasing') > 10 AS ffd_above_optimum,
       bool_and(bound = 10) AS bound_is_sql_l1_bound,
       bool_and((proven_optimal = 1.0) = (gap = 0 AND bins_used = bound)) AS exact_means_gap_zero_and_bound_met
FROM vm_scores;

.print ''
.print 'Done.'
